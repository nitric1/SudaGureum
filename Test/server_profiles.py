"""Exercise the configured IRC profile through the signed-in web interface and IRC."""

import argparse
from contextlib import closing, ExitStack
from html import escape
import os
from pathlib import Path
import re
import sqlite3
import ssl
import subprocess
import tempfile
import uuid

from channel_join import available, joined_id
from channel_list import channel_rows
from channel_part import PartIrc, part, state
from channel_routing import check_messages, response_json, submit_to
from channel_unread import acknowledge
from multiple_servers import Network, add_profile, join_dev
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage2_outcomes import FeedbackIrc
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD
from stage5_collection import application
from stage5_reconnect import wait_https


def check_server_list(cookie, name):
    status, headers, body = request(path="/servers", cookie=cookie)
    check(status == 200 and headers.get("Cache-Control") == "no-store", (status, headers))
    check(escape(name) in body, "Saved server missing from the server list")


def configured_profile(executable, directory):
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(directory / "cert.pem", directory / "key.pem")
    irc = PartIrc()
    irc.context = tls
    other = PartIrc()
    try:
        values = prepare(executable, directory, irc, directory, "#send")
        name, nickname, channel = "Home <IRC>", values["irc_nickname"], values["irc_channel"]
        values.update(irc_server_name=name, irc_tls="true", irc_ca_file=str(directory / "cert.pem"),
                      irc_connect_timeout_sec="7")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            check('href="/servers"' in request(path="/", cookie=cookie)[2], "No navigation to servers")
            check_server_list(cookie, name)
            record, = channel_rows(archive, values)
            check(irc.targets("JOIN") == [channel], irc.frames)
            check(part(cookie, csrf(cookie), record[0])[0] == 303, "Could not leave the seed channel")
            eventually(lambda: irc.targets("PART") == [channel], "Missing IRC PART for the seed channel")
            irc.confirm_part(conn, channel)
            state(cookie, record[0], "Archived")
            sign_out(cookie)
            status, _, page = request(path="/servers", cookie=cookie)
            check(status in (303, 401) and escape(name) not in page, "Signed-out profile was exposed")

        changed = dict(values, irc_server_name="Different seed", irc_host="localhost", irc_port=str(other.port),
                       irc_tls="false", irc_ca_file=str(directory / "unused-ca.pem"),
                       irc_connect_timeout_sec="1", irc_nickname="OtherNick", irc_channel="#new")
        for run in range(2):
            with irc.changed:
                irc.frames.clear()
            with application(executable, directory, changed):
                irc.wait(nickname, f"NICK :{nickname}")
                ping(irc, irc.connections[-1], nickname, f"saved-profile-{run}")
                check(irc.targets("JOIN") == [] and not other.connections, "IRC seed was reapplied")
                cookie = login(values)
                check_server_list(cookie, name)
                check(channel_rows(archive, values) == [(record[0], channel, 0, 0)], "Left channel was reseeded")
        with closing(sqlite3.connect(archive)) as db:
            profiles = db.execute("SELECT displayName, host, port, tls, caFile, registrationTimeoutSec, nickname,"
                                  " desiredConnection, originalProfile FROM ChannelServer WHERE userId=?",
                                  (values["user_id"],)).fetchall()
            check(profiles == [(name, values["irc_host"], irc.port, 1, values["irc_ca_file"], 7, nickname, 1, 1)],
                  "Restart changed or duplicated the saved profile")
            db.execute("UPDATE ChannelServer SET desiredConnection=0 WHERE userId=?", (values["user_id"],))
            db.commit()
        connections = len(irc.connections)
        with application(executable, directory, changed):
            wait_https()
            check_server_list(login(values), name)
        check(len(irc.connections) == connections and not other.connections, "Stopped profile opened a connection")
    finally:
        irc.close()
        other.close()
    print("PASS: authenticated server list, saved TLS profile, one-time channel seed and two restarts")


def rename(cookie, token, key, display_name):
    return request("POST", "/server/rename", {"server": key, "display_name": display_name, "csrf": token}, cookie)


def restart_both_stopped(executable, directory, certs):
    with closing(PartIrc()) as a, closing(Network()) as b:
        values = prepare(executable, directory, a, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        first = values["irc_server_name"]
        with web_server(executable, directory, a, values) as conn:
            check(len(a.connections) == 1 and a.targets("JOIN") == ["#send"], "Expected a single seeded JOIN")
            initial = str(channel_rows(archive, values)[0][0])
            cookie = login(values)
            token = csrf(cookie)
            second = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, second, "connect")
            b.wait_registered("OtherNick")
            kept = join_dev(cookie, token, first, "saved-key")
            state(cookie, kept, "Joined")
            check(rename(cookie, token, first, "Renamed A")[0] == 303, "Rename failed")
            check(part(cookie, token, initial)[0] == 303, "Could not leave the seed channel")
            eventually(lambda: a.targets("PART") == ["#send"], "Missing seed PART")
            a.confirm_part(conn, "#send")
            state(cookie, initial, "Archived")
            for server in (first, second):
                checked_control(cookie, token, server, "stop")
        with a.changed:
            a.frames.clear()
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            token = csrf(cookie)
            check_server_list(cookie, "Renamed A")
            check_server_list(cookie, "Network B")
            check(len(a.connections) == len(b.connections) == 1, "A stopped profile reconnected on startup")
            state(cookie, initial, "Archived")
            check(not available(cookie, kept), "Stopped profile was writable")
            checked_control(cookie, token, first, "connect")
            state(cookie, kept, "Joined")
            ping(a, a.connections[-1], "Collector", "after-rejoin")
            check(a.targets("JOIN") == ["#dev"] and len(b.connections) == 1, "Reconnect reapplied the seed or woke B")
            state(cookie, initial, "Archived")
    print("PASS: two stopped profiles survive restart and connecting the renamed first profile preserves Leave")


def rename_profile(executable, directory, certificates):
    irc = FeedbackIrc(labels=True)
    try:
        values = prepare(executable, directory, irc, certificates, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        owner, key = values["user_id"], values["irc_server_name"]
        with web_server(executable, directory, irc, values):
            first = channel_rows(archive, values)[0][0]
        # Put an offline profile first in sort order, with the same channel spelling on both profiles.
        with closing(sqlite3.connect(archive)) as db, db:
            db.execute("INSERT INTO ChannelServer(userId,serverName,displayName,initialChannel,host,port,"
                       "encoding,nickname,tls,registrationTimeoutSec,desiredConnection,originalProfile)"
                       " VALUES(?,'aaa','Offline','#send','localhost',6667,'UTF-8','Other',0,30,0,0)", (owner,))
            other = db.execute("INSERT INTO Channel(userId,serverName,channel,desiredMembership,readPosition)"
                               " VALUES(?,'aaa','#send',0,0)", (owner,)).lastrowid
            for network in (key, "aaa"):
                db.execute("INSERT INTO Log(userId,serverName,channel,logTime,nickname,logType,message)"
                           " VALUES(?,?,'#send',1,'Peer',5,?)", (owner, network, network + " history"))
            read_id = db.execute("SELECT idx FROM Log WHERE message=?", (key + " history",)).fetchone()[0]
        bookmark = f"/history?channel={first}"
        name = 'Project <IRC> & "friends" 구름'
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            check_messages(cookie, "/history", [key + " history"])
            check_messages(cookie, f"/history?channel={other}", ["aaa history"])
            check(acknowledge(cookie, token, first, read_id)[0] == 200, "Bookmark read acknowledgement failed")
            revoked = login(values)
            old_token = csrf(revoked)
            sign_out(revoked)
            check(rename(revoked, old_token, key, name)[0] == 401, "Revoked session renamed a profile")
            check(rename(cookie, "invalid", key, name)[0] == 403, "Rename accepted an invalid CSRF token")
            check(rename(cookie, token, "unknown", name)[0] == 404, "Unknown profile fell back to a saved one")
            check(rename(cookie, token, key, "   ")[0] == 400, "Blank name was accepted")
            with closing(sqlite3.connect(archive)) as db:
                db.execute("CREATE TRIGGER block_rename BEFORE UPDATE OF displayName ON ChannelServer"
                           " BEGIN SELECT RAISE(ABORT,'temporary failure'); END")
            check(rename(cookie, token, key, name)[0] == 503, "Failed profile write was reported as saved")
            check(escape(name) not in request(path="/servers", cookie=cookie)[2], "Failed rename became visible")
            with closing(sqlite3.connect(archive)) as db:
                db.execute("DROP TRIGGER block_rename")
            identifier = uuid.uuid4().hex
            check(submit_to(cookie, token, first, identifier, "before rename") in (200, 202), "Send failed")
            barrier = irc.barrier(0)
            outcome = f"/submission?channel={first}&id={identifier}"
            check(response_json(cookie, outcome)["feedback_pending"], "Expected pending send feedback")
            connections = len(irc.connections)
            status, headers, _ = rename(cookie, token, key, name)
            check(status == 303 and headers.get("Location") == "/servers", (status, headers))
            check_server_list(cookie, name)
            page = request(path="/servers", cookie=cookie)[2]
            snapshot = response_json(cookie, "/unread?settings=1")
            saved = next(server for server in snapshot["server_names"] if server["key"] == key)
            compact = lambda text: re.sub(r">\s+<", "><", text).strip()
            check(compact(saved["row_html"]) in compact(page), "Server update row differs from its initial page")
            check(compact(saved["join_html"]) in compact(page), "Server update join form differs from its initial page")
            check(escape(name) in saved["row_html"] and "&amp;lt;" not in saved["row_html"],
                  "Server display values were not escaped exactly once")
            check(f'name="csrf" value="{token}"' in saved["row_html"] and
                  f'name="csrf" value="{token}"' in saved["join_html"], "Fragment lost the current session token")
            known = response_json(cookie, f'/unread?settings=1&known_servers={len(snapshot["server_names"])}')
            check(all("row_html" not in server and "join_html" not in server for server in known["server_names"]),
                  "Known server rows were included in the update")
            check(response_json(cookie, outcome)["feedback_pending"], "Rename lost the pending send")
            irc.pong(conn, barrier)
            eventually(lambda: not response_json(cookie, outcome)["feedback_pending"], "Send feedback did not settle")
            check(response_json(cookie, outcome)["state"] == "sent", "Rename changed the send outcome")
            check(irc.wire_messages() == [("Collector", "PRIVMSG #send :before rename")], irc.wire_messages())
            check(len(irc.connections) == connections, "Rename reconnected IRC")
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            check_server_list(cookie, name)
            for path in (bookmark, "/history"):
                page = check_messages(cookie, path, [key + " history", "before rename"])
                check(escape(name) in page, "Renamed server missing after restart")
            check_messages(cookie, f"/history?channel={other}", ["aaa history"])
            check(channel_rows(archive, values) == [(first, "#send", 1, read_id)], "Rename reset read progress")
            form = dict(csrf=csrf(cookie), name="#new")
            check(request("POST", "/join", form, cookie)[0] == 400, "An offline second profile allowed an ambiguous JOIN")
            joined_id(request("POST", "/join", dict(form, server=key), cookie))
            irc.wait("Collector", "JOIN :#new")
    finally:
        irc.close()
    print("PASS: rename isolation, saved bookmark and read position, delayed send outcome and original-profile routing")


def browser_restart(executable, directory, certs, browser_channel):
    with closing(Network()) as irc, ExitStack() as server:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        server.enter_context(web_server(executable, directory, irc, values))
        channel = channel_rows(archive, values)[0][0]
        irc.hold_feedback = True
        command = ["node", Path(__file__).with_suffix(".cjs"), browser_channel, str(channel)]
        env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
        with subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as browser:
            try:
                check(browser.stdout.readline().strip() == "release feedback", "Browser did not finish renaming")
                irc.release(irc.feedback.get(timeout=5))
                print("ok", file=browser.stdin, flush=True)
                check(browser.stdout.readline().strip() == "restart", "Browser did not observe the settled send")
                check(len(irc.connections) == 1 and irc.wire_messages() == [("Collector", "PRIVMSG #send :send before rename")],
                      "Rename reconnected or duplicated a send")
                server.close()
                server.enter_context(web_server(executable, directory, irc, values))
                print("ok", file=browser.stdin, flush=True)
                check(browser.wait(timeout=30) == 0 and not irc.wire_messages(), "Restart lost browser state or replayed a send")
            finally:
                if browser.poll() is None:
                    browser.kill()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-server-profiles-") as temporary:
        directory = Path(temporary)
        certificate(directory, args.openssl)
        configured_profile(args.executable.resolve(), directory)
        rename_directory = directory / "rename"
        rename_directory.mkdir()
        rename_profile(args.executable.resolve(), rename_directory, directory)
        stopped_directory = directory / "both-stopped"
        stopped_directory.mkdir()
        restart_both_stopped(args.executable.resolve(), stopped_directory, directory)
        if args.browser_channel:
            browser_dir = directory / "browser-restart"
            browser_dir.mkdir()
            browser_restart(args.executable.resolve(), browser_dir, directory, args.browser_channel)
