"""Exercise unread nickname mentions on two independent IRC servers."""

import argparse
from contextlib import ExitStack, closing
from html import unescape
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import tempfile

from fixture_sql import connect_archive, seed_log
from channel_part import state
from channel_routing import response_json
from channel_unread import acknowledge, row_id
from multiple_servers import Network, add_profile, join_dev, send_message, unread
from server_connections import checked_control
from server_profiles import rename
from stage1_integration import certificate, check
from stage1_send import Peer, csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


def page(cookie, path="/mentions"):
    status, headers, body = request(path=path, cookie=cookie)
    check(status == 200 and headers.get("Cache-Control") == "no-store", (status, path))
    return body


def entries(body):
    return [(channel, message, unescape(link), unescape(label)) for message, channel, link, label in
            re.findall(r'<li data-message-id="(\d+)" data-channel-id="(\d+)"><a href="([^"]+)">([^<]*)</a></li>', body)]


def list_mentions(cookie):
    body = page(cookie)
    latest = entries(body)
    older = re.search(r'id="older-mentions" href="([^"]+)"', body)
    if older:
        check(len(latest) == 50, "Partial first page offered older mentions")
        latest.extend(entries(page(cookie, older[1])))
    return latest


def mention_case(executable, directory, browser_channel):
    with ExitStack() as stack:
        a, b = [stack.enter_context(closing(Network())) for _ in range(2)]
        values = prepare(executable, directory, a, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        original = values["irc_server_name"]
        with web_server(executable, directory, a, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            initial = page(cookie)
            empty = response_json(cookie, "/mentions/updates")
            check(entries(initial) == [] and empty["rows_html"] == "" and empty["older"] == ""
                  and '<p id="mentions-empty">No unread mentions on this page.</p>' in initial
                  and 'id="older-mentions" hidden' in initial, "Empty mention state changed")
            for path in ("/channels", "/servers", "/history", "/unread-channels"):
                check('href="/mentions"' in page(cookie, path), ("Missing mention navigation", path))
            other = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, other, "connect")
            b.wait_registered("OtherNick")
            first = join_dev(cookie, token, original, "secret-a")
            second = join_dev(cookie, token, other, "secret-b")
            for channel in (first, second):
                state(cookie, channel, "Joined")
            peer_a = stack.enter_context(closing(Peer(a, "#dev")))
            peer_b = stack.enter_context(closing(Peer(b, "#dev")))
            a.echo = True
            own = send_message(cookie, token, first, "Collector: from the browser")
            eventually(lambda: response_json(cookie, own)["state"] == "sent", "Own send did not settle")
            with closing(connect_archive(archive)) as db, db:
                foreign = 2**53 + 5
                seed_log(db, foreign, 'someone else', original, '#dev', 1, 'Peer', 5, 'foreign mention', 1, 1)
            a.send(conn, b":local 005 Collector CASEMAPPING=rfc1459 :supported\r\n")
            b.send(b.connections[0], b":local 005 OtherNick CASEMAPPING=unknown :supported\r\n")
            a.send(conn, b":Collector!test@localhost PRIVMSG #dev :Collector: own echo\r\n"
                         b":Peer!test@localhost TOPIC #dev :Collector: topic\r\n"
                         b":Peer!test@localhost NOTICE #dev :Collector: notice\r\n")
            sign_out(cookie)
            for path, denied in (("/mentions", 303), ("/mentions/updates", 401),
                                 (f"/history?conversation={first}&message={foreign}", 303)):
                status, _, body = request(path=path, cookie=cookie)
                check(status == denied and "#dev" not in body, ("Revoked session", path, status))
            partial = '\x01ACTION waves <& "구름"> at Collector\x01'
            peer_a.send(partial)
            peer_a.send("context before")
            target_text = "COLLECTOR: <old & offline>"
            peer_a.send(target_text)
            peer_a.send("context after")
            # Ensure this nickname was current when the first messages arrived.
            with closing(connect_archive(archive)) as db:
                eventually(lambda: db.execute("SELECT 1 FROM Log WHERE message='context after'").fetchone(),
                           "Missing A messages")
            a.rename(conn, "New[Nick]")
            ping(a, conn, "New[Nick]", "new-nickname")
            peer_a.send("Collector: previous nickname")
            peer_b.send("Collector: only on A")
            peer_b.send("othernick: wrong case on B")
            peer_b.send("OtherNick-extra")
            new_nick = "hello, new{nick}!"
            peer_a.send(new_nick)
            for index in range(51):
                peer_a.send(f"New[Nick]: page {index}")
            for index in range(105):
                peer_a.send(f"context line {index}")
            # Establish the older-page boundary after A's full stream, across independent IRC workers.
            with closing(connect_archive(archive)) as db:
                eventually(lambda: db.execute("SELECT 1 FROM Log WHERE message='context line 104'").fetchone(),
                           "A's mention context did not commit before B's page boundary")
            peer_b.send("OtherNick: keep on B")
            cookie = login(values)
            token = csrf(cookie)
            eventually(lambda: len(list_mentions(cookie)) == 55, "Unexpected offline mentions")
            checked_control(cookie, token, other, "stop")
            check(rename(cookie, token, other, original)[0] == 303, "Could not reuse a display name")
            labels = {first: f"{original} ({values['irc_host']}:{a.port})", second: f"{original} (127.0.0.1:{b.port})"}
            check(all(label.startswith(labels[channel] + " / #dev") for channel, _, _, label in list_mentions(cookie)),
                  "Duplicate profile names made mention links ambiguous")
            for path in ("/unread-channels", "/channels"):
                listing = page(cookie, path)
                for label in labels.values():
                    check(label in listing, ("Missing disambiguated label", path, label))
            for cid, key in ((first, original), (second, other)):
                label = f'<span data-server-label="{key}">{labels[cid]}</span>'
                history = re.sub(r"\s+", " ", page(cookie, "/history?conversation=" + cid))
                check('<h2 class="workspace-title" title="#dev">#dev</h2>' in history and
                      f'<p class="workspace-context"><span class="workspace-server-context">{label}' in history and f"Send to #dev on {label}" in history,
                      "History or composer lost the profile identity")
            same_endpoint = dict(csrf=token, server=other, host=values["irc_host"], port=str(a.port), nickname="OtherNick")
            check(request("POST", "/server/edit", same_endpoint, cookie)[0] == 303, "Could not share an endpoint")
            profiles = response_json(cookie, "/unread")["server_names"]
            check(len({s["label"] for s in profiles}) == 2 and all(s["name"] == original for s in profiles),
                  "Matching endpoints lost their identity or changed the editable name")
            check(rename(cookie, token, other, "Network B")[0] == 303, "Could not restore the unique display name")
            saved = list_mentions(cookie)
            initial = page(cookie)
            updates = response_json(cookie, "/mentions/updates")
            check(entries(updates["rows_html"]) == entries(initial), "Mention fragments differ from the initial page")
            older = updates["older"]
            check(older and f'href="{older}"' in initial, "Mention update lost the older-page boundary")
            earlier = response_json(cookie, older.replace("/mentions?", "/mentions/updates?"))
            check(entries(earlier["rows_html"]) == entries(page(cookie, older)),
                  "Earlier mention fragments differ from their page")
            check("&amp;lt;" not in earlier["rows_html"] and "&lt;&amp; &quot;구름&quot;&gt;" in earlier["rows_html"],
                  "Action preview was not escaped exactly once")
            check(any(label.endswith('* Peer waves <& "구름"> at Collector')
                      for _, _, _, label in entries(earlier["rows_html"])), "Action preview formatting changed")
            expected = {row_id(archive, text) for text in
                        [partial, target_text, new_nick, "OtherNick: keep on B"] + [f"New[Nick]: page {i}" for i in range(51)]}
            ids = [row[1] for row in saved]
            check(ids == sorted(expected, key=int, reverse=True), "Wrong match or unstable pagination")
            target = row_id(archive, target_text)
            target_row = next(row for row in saved if row[1] == target)
            check(target_row[0] == first and all(text in target_row[3] for text in (original, "#dev", "Peer", target_text)),
                  "A mention was mislabeled")
            check(any(channel == second and "Network B" in label for channel, _, _, label in saved), "Missing B label")
            b_mention = row_id(archive, "OtherNick: keep on B")
            for channel, mid, link, _ in saved:
                owner = second if mid == b_mention else first
                check(channel == owner and link == f"/history?conversation={owner}&message={mid}#message-{mid}",
                      "Mention link did not identify its original conversation and message")
            context = page(cookie, target_row[2].split("#")[0])
            check(f'id="message-{target}"' in context and "context before" in context and "context after" in context
                  and "context line 104" not in context and target_text not in context, "Anchor lost its context or escaping")
            for path, status in ((f"/history?conversation={second}&message={target}", 404),
                                 (f"/history?conversation={first}&message={foreign}", 404),
                                 (f"/history?message={target}", 400),
                                 (f"/history?conversation={first}&before=2&message={target}", 400),
                                 ("/mentions?before=0", 400), ("/mentions/updates?before=1&before=2", 400)):
                check(request(path=path, cookie=cookie)[0] == status, ("Invalid reference accepted", path))
            check(unread(cookie)[first]["read_position"] == "0", "Opening a mention advanced the channel")
        with web_server(executable, directory, a, values):
            cookie = login(values)
            check(list_mentions(cookie) == saved, "Restart or stopped B changed receipt-time mentions")
            first_mention = row_id(archive, partial)
            check(acknowledge(cookie, csrf(cookie), first, first_mention)[0] == 200, "Partial read failed")
            check(list_mentions(cookie) == [row for row in saved if row[1] != first_mention],
                  "A partial read cleared newer mentions in the same channel")
            if browser_channel:
                env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
                command = ["node", Path(__file__).with_suffix(".cjs"), browser_channel, first, second, target,
                           row_id(archive, new_nick), b_mention]
                state(cookie, first, "Joined")
                with subprocess.Popen(command, stdout=subprocess.PIPE, text=True, env=env) as browser:
                    try:
                        check(browser.stdout.readline().strip() == "ready for live mention", "Browser did not open mentions")
                        peer_a.send("Collector: live after restart")
                        output, _ = browser.communicate(timeout=90)
                        check(browser.returncode == 0, "Browser mention verification failed")
                        print(output, end="")
                    finally:
                        if browser.poll() is None:
                            browser.kill()
            else:
                check(acknowledge(cookie, csrf(cookie), first, row_id(archive, "context line 104"))[0] == 200,
                      "Could not acknowledge A")
            check([row[0] for row in list_mentions(cookie)] == [second], "Reading A affected mentions on stopped B")
    print("PASS: receipt-time identity, filtered and paged mentions, protected history anchors, stopped server and restart")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-mentions-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        mention_case(args.executable.resolve(), directory, args.browser_channel)
