"""Exercise the account-wide unread list through HTTPS, IRC peers and the browser."""

import argparse
from contextlib import ExitStack, closing
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import tempfile

from fixture_sql import connect_archive
from channel_part import state
from channel_routing import response_json
from channel_topic import set_topic
from channel_unread import acknowledge, counts, row_id
from multiple_servers import Network, add_profile, join_dev, send_message, unread
from server_connections import checked_control
from server_profiles import rename
from stage1_integration import certificate, check
from stage1_send import Peer, csrf
from stage2_integration import eventually
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


LIST = "/unread-channels"


def live_browser(browser_channel, values, first, second, before, cookie, token, other, peer, archive):
    env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
    cmd = ["node", Path(__file__).with_suffix(".cjs"), browser_channel, values["irc_server_name"], first, second, before]
    with subprocess.Popen(cmd, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, encoding="utf-8") as browser:
        try:
            for line in browser.stdout:
                command = line.strip()
                if command == "stop B":
                    checked_control(cookie, token, other, "stop")
                    state(cookie, second, "Server stopped")
                elif command == "reconnect B":
                    checked_control(cookie, token, other, "connect")
                    state(cookie, second, "Joined")
                elif command == "rename B":
                    check(rename(cookie, token, other, "B & <friends>")[0] == 303, "Profile rename failed")
                else:
                    peer.send(command)
                    with closing(connect_archive(archive)) as db:
                        eventually(lambda: db.execute("SELECT 1 FROM Log WHERE message=?", (command,)).fetchone(),
                                   "New peer message was not archived")
                print("ok", file=browser.stdin, flush=True)
            check(browser.wait(timeout=10) == 0, "Unread browser scenario failed")
        finally:
            if browser.poll() is None:
                browser.kill()


def unread_case(executable, directory, browser_channel):
    with ExitStack() as stack:
        a, b = [stack.enter_context(closing(Network())) for _ in range(2)]
        values = prepare(executable, directory, a, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        original = values["irc_server_name"]
        with web_server(executable, directory, a, values):
            cookie = login(values)
            token = csrf(cookie)
            for path in ("/channels", "/servers", "/history"):
                check(f'href="{LIST}"' in request(path=path, cookie=cookie)[2], ("Unread navigation missing", path))
            other = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, other, "connect")
            b.wait_registered("OtherNick")
            # Exercise ID handling beyond JavaScript's precise Number range.
            with closing(connect_archive(archive)) as db, db:
                db.execute("UPDATE sqlite_sequence SET seq=? WHERE name='Conversation'", (2**53,))
            first = join_dev(cookie, token, original, "key-a")
            second = join_dev(cookie, token, other, "key-b")
            for channel in (first, second):
                state(cookie, channel, "Joined")
            peer_a = stack.enter_context(closing(Peer(a, "#dev")))
            peer_b = stack.enter_context(closing(Peer(b, "#dev")))
            a.echo = True
            own = send_message(cookie, token, first, "outgoing echo")
            eventually(lambda: response_json(cookie, own)["state"] == "sent", "Outgoing send did not settle")
            set_topic(peer_b, "#dev", "Topic on B")
            check(counts(cookie, LIST) == {}, "Empty list included a topic, own echo or zero-count channel")
            check('<p id="unread-empty">No unread channels.</p>' in request(path=LIST, cookie=cookie)[2]
                  and response_json(cookie, LIST + "/updates")["channels"] == [], "Empty unread state was not rendered")
            sign_out(cookie)
            for path in (LIST, LIST + "/updates", "/unread"):
                status, _, page = request(path=path, cookie=cookie)
                check(status in (303, 401) and "#dev" not in page and "Network B" not in page, "Revoked session saw unread data")
            for text in ("first on A", "second on A"):
                peer_a.send(text)
            for text in ("first on B", "second on B", "third on B"):
                peer_b.send(text)
            cookie = login(values)
            token = csrf(cookie)
            expected = {first: "2", second: "3"}
            eventually(lambda: counts(cookie, LIST) == expected, "Offline messages were not counted separately")
            if not browser_channel:
                checked_control(cookie, token, other, "stop")
                check(counts(cookie, LIST) == expected, "Stopping B changed unread counts")
            snapshot = response_json(cookie, LIST + "/updates")
            check({item["channel"]: item["unread"] for item in snapshot["channels"]} == expected
                  and all(set(server) <= {"key", "name"} for server in snapshot.get("server_names", []))
                  and "<form" not in str(snapshot), "Live unread snapshot included unrelated controls or missed stopped B")
            scope = snapshot["unread_scope"]
            another_login = login(values)
            check(scope and scope not in cookie and scope != token
                  and response_json(another_login, LIST + "/updates")["unread_scope"] != scope,
                  "Tabs from different logins shared a notification scope or exposed an authentication token")
            sign_out(another_login)
            before = row_id(archive, "third on B")
            status, headers, page = request(path=LIST, cookie=cookie)
            check(status == 200 and headers.get("Cache-Control") == "no-store" and "Network B" in page
                  and original in page and all(f'href="/history?conversation={channel}"' in page for channel in expected),
                  "Unread page lacked labeled conversation links or allowed caching")
            check("key-a" not in page and "key-b" not in page, "Unread page exposed a channel key")
            compact = lambda text: re.sub(r">\s+<", "><", text).strip()
            check(all(compact(row["row_html"]) in compact(page) for row in snapshot["channels"]),
                  "Unread update rows differ from the initial list")
            check('<p id="unread-empty" hidden>' in page and
                  all(token not in row["row_html"] for row in snapshot["channels"]),
                  "Unread row exposed a form token or showed the empty state")
            older = f"/history?conversation={second}&before={before}"
            check("first on B" in request(path=older, cookie=cookie)[2], "Earlier history unavailable on stopped server")
            saved = unread(cookie)
            check(saved[first]["read_position"] == saved[second]["read_position"] == "0", "Listing advanced a read position")
            if browser_channel:
                live_browser(browser_channel, values, first, second, before, cookie, token, other, peer_b, archive)
                remaining = {}
            else:
                check(acknowledge(cookie, token, second, before)[0] == 200, "Could not acknowledge stopped B")
                remaining = {first: "2"}
            check(counts(cookie, LIST) == remaining, "Confirmed reads did not match the remaining unread rows")
        with web_server(executable, directory, a, values):
            check(counts(login(values), LIST) == remaining, "Cleared row returned after restart")
    print("PASS: same-name channels, offline collection, stopped history, read isolation, revocation and restart")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-unread-channels-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        unread_case(args.executable.resolve(), directory, args.browser_channel)
