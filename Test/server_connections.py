"""Control a saved server from HTTPS and observe its IRC connections and archive."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import tempfile
import threading
import uuid

from fixture_sql import connect_archive
from channel_join import available, join, joined_id
from channel_part import PartIrc, part, state
from channel_routing import response_json, submit_to
from keyed_join import post_key
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage5_collection import application
from stage5_reconnect import wait_https


class ControlIrc(PartIrc):
    def __init__(self):
        self.hold_registration = False
        self.registration = threading.Event()
        super().__init__()

    def send(self, conn, data):
        if self.hold_registration and data.startswith(b":local 001 "):
            self.registration.set()
            return
        super().send(conn, data)


def control(cookie, token, server, action):
    return request("POST", "/server/" + action, {"server": server, "csrf": token}, cookie)


def checked_control(cookie, token, server, action):
    status, headers, body = control(cookie, token, server, action)
    check(status == 303 and headers.get("Location") == "/servers", (action, status, body))


def twice(sessions, server, action):
    with ThreadPoolExecutor(max_workers=2) as pool:
        futures = [pool.submit(checked_control, cookie, token, server, action) for cookie, token in sessions]
        for future in futures:
            future.result()


def browser_controls(browser_channel, cookie, server, irc, key):
    connections = len(irc.connections)
    first_frame = len(irc.frames)
    command = ["node", Path(__file__).with_suffix(".cjs"), browser_channel, server]
    subprocess.run(command, env=dict(os.environ, SUDA_TEST_SESSION=cookie), check=True, timeout=60)
    eventually(lambda: len(irc.connections) > connections and irc.connections[-1] in irc.closed,
               "The browser's Stop did not close the resumed connection")
    with irc.changed:
        check(not irc.changed.wait_for(lambda: len(irc.connections) > connections + 1, timeout=3.6),
              "Duplicate browser controls opened extra connections")
        frames = [line for _, line in irc.frames[first_frame:]]
        check(frames.count("NICK :Collector") == 1, "Duplicate registration from two tabs")
        check(sorted(line for line in frames if line.startswith("JOIN ")) == sorted(["JOIN :#send", "JOIN #private :" + key]),
              "The wire did not show exactly one JOIN for each desired channel")
    print("PASS: duplicate Connect and Stop from two Chrome tabs produce one registration and one keyed resume")


def stop_resume(executable, directory, certs, browser_channel=None):
    irc = ControlIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        server = values["irc_server_name"]
        archive = Path(values["data_path"]) / "Archive.db"
        key = uuid.uuid4().hex
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            second = login(values)
            sessions = [(cookie, token), (second, csrf(second))]
            revoked = login(values)
            revoked_token = csrf(revoked)
            sign_out(revoked)
            for action in ("connect", "stop"):
                check(control(revoked, revoked_token, server, action)[0] == 401, "Revoked session accepted")
                check(control(cookie, "", server, action)[0] in (400, 403), "Missing CSRF protection")
                check(control(cookie, token, "unknown", action)[0] == 404, "Unknown server accepted")
            check('action="/server/stop"' in request(path="/servers", cookie=cookie)[2], "Stop control missing")
            channel = joined_id(post_key(cookie, token, "#private", key))
            state(cookie, channel, "Joined")
            left = joined_id(join(cookie, token, "#left"))
            state(cookie, left, "Joined")
            part(cookie, token, left)
            eventually(lambda: irc.targets("PART") == ["#left"], "Missing PART")
            irc.confirm_part(conn, "#left")
            state(cookie, left, "Archived")
            irc.send(conn, b":Peer!p@localhost PRIVMSG #private :saved message\r\n")
            ping(irc, conn, "Collector", "collected")
            with closing(connect_archive(archive)) as db:
                db.execute("CREATE TRIGGER block_stop BEFORE UPDATE OF desiredConnection ON ServerProfile BEGIN SELECT RAISE(ABORT,'fixture write failure'); END")
            check(control(cookie, token, server, "stop")[0] == 503, "Unsaved Stop reported success")
            with closing(connect_archive(archive)) as db:
                db.execute("DROP TRIGGER block_stop")
            check(available(cookie, channel), "Failed Stop disconnected the server")
            written, queued = uuid.uuid4().hex, uuid.uuid4().hex
            check(submit_to(cookie, token, channel, written, "written once") in (200, 202), "Send failed")
            irc.barrier(0)
            check(submit_to(cookie, token, channel, queued, "queued") in (200, 202), "Queue failed")
            twice(sessions, server, "stop")
            eventually(lambda: conn in irc.closed, "Stop left the transport open")
            check(not available(cookie, channel), "Stopped channel remained writable")
            for identifier, expected in ((written, "unknown"), (queued, "failed")):
                outcome = response_json(cookie, f"/submission?id={identifier}&conversation={channel}")
                check(outcome["state"] == expected, outcome)
            with closing(connect_archive(archive)) as db:
                check(db.execute("SELECT c.target,COUNT(*) FROM CollectionGap g JOIN Conversation c ON c.idx=g.conversationId WHERE g.resumedAt IS NULL AND c.kind='channel' AND c.target IN ('#private','#send') GROUP BY c.target ORDER BY c.target").fetchall()
                      == [("#private", 1), ("#send", 1)], "Stop produced missing or duplicate gaps")

        with irc.changed:
            irc.frames.clear()
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            token = csrf(cookie)
            second = login(values)
            sessions = [(cookie, token), (second, csrf(second))]
            check(len(irc.connections) == 1, "Stopped profile reconnected at startup")
            check("saved message" in request(path=f"/history?conversation={channel}", cookie=cookie)[2], "History lost")
            check('action="/server/connect"' in request(path="/servers", cookie=cookie)[2], "Connect control missing")

            irc.hold_registration = True
            twice(sessions, server, "connect")
            check(irc.registration.wait(5), "No registration attempt")
            held = irc.connections[-1]
            checked_control(cookie, token, server, "stop")
            eventually(lambda: held in irc.closed, "Stop failed during registration")
            irc.hold_registration = False
            twice(sessions, server, "connect")
            state(cookie, channel, "Joined")
            check(len(irc.connections) == 3, "Overlapping or missing connection attempts")
            check(sorted(irc.targets("JOIN")) == ["#private", "#send"], "Unexpected restored memberships")
            check(any(f"JOIN #private :{key}" == line for _, line in irc.frames), "Stored channel key was lost")
            check(not irc.wire_messages(), "A stopped send was retransmitted")
            current = irc.connections[-1]
            current.shutdown(socket.SHUT_RDWR)
            eventually(lambda: not available(cookie, channel), "Transport loss was not observed")
            checked_control(cookie, token, server, "stop")
            with irc.changed:
                check(not irc.changed.wait_for(lambda: len(irc.connections) > 3, timeout=3.6),
                      "Scheduled retry survived Stop")
            if browser_channel:
                browser_controls(browser_channel, cookie, server, irc, key)
    finally:
        irc.close()
    print("PASS: durable Stop, duplicate controls, queued sends, gaps, keyed resume and canceled registration/retry")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-connections-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        stop_resume(args.executable.resolve(), directory, directory, args.browser_channel)
