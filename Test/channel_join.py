"""Exercise web channel joins through HTTPS and an independent local IRC peer."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import tempfile
import uuid

from fixture_sql import connect_archive
from channel_routing import check_messages, response_json, submit_to
from stage1_integration import certificate, check
from stage1_send import Peer, SendingIrc, csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


class JoinIrc(SendingIrc):
    def __init__(self):
        self.held = set()
        super().__init__(echo=True)

    def confirm(self, conn, channel):
        if self.names[conn] != "Collector" or channel.lower() not in self.held:
            super().confirm(conn, channel)

    def joins(self):
        with self.changed:
            return [line[5:].lstrip(":") for nick, line in self.frames if nick == "Collector" and line.startswith("JOIN ")]


def join(cookie, token, name):
    return request("POST", "/join", {"csrf": token, "name": name}, cookie)


def composer_join(cookie, token, name, server, **extra):
    return request("POST", "/join", dict(csrf=token, name=name, server=server, mode="composer", **extra), cookie)


def joined_id(response):
    status, headers, _ = response
    location = headers.get("Location", "")
    check(status == 303 and re.fullmatch(r"/history\?conversation=[1-9][0-9]*", location), (status, location))
    return location.partition("=")[2]


def membership(cookie, channel):
    return response_json(cookie, f"/updates?conversation={channel}&after=0&revision=0")["membership_status"]


def available(cookie, channel):
    return response_json(cookie, f"/send-availability?conversation={channel}")["available"]


def ordinary_case(executable, directory, certs):
    irc = JoinIrc()
    irc.held.add("#help")
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            first = joined_id(join(cookie, token, "#send"))
            baseline = irc.joins()
            with closing(connect_archive(archive)) as db:
                server, = db.execute("SELECT serverName FROM ServerProfile").fetchone()
            check(join(None, token, "#new")[0] == 401 and join(cookie, "0" * 64, "#new")[0] == 403,
                  "Join did not require the session and its CSRF token")
            check(composer_join(None, token, "#new", server)[0] == 401 and
                  composer_join(cookie, "0" * 64, "#new", server)[0] == 403, "Composer join bypassed authorization")
            check(request("POST", "/join", dict(csrf=token, name="#new", mode="composer"), cookie)[0] == 400,
                  "Composer join inferred a server")
            for key in ("", uuid.uuid4().hex):
                check(composer_join(cookie, token, "#new", server, key=key)[0] == 400,
                      "Composer join accepted a key field")
            for invalid in ("#", "~unsupported", "#one #two", "#one\u0000"):
                check(composer_join(cookie, token, invalid, server)[0] == 400, "Composer join accepted an invalid target")
            for invalid in ("", "0", "nickname", "#a,#b", "#a #b", "#a\r\n", "#" + "구" * 171):
                check(join(cookie, token, invalid)[0] == 400, "Accepted an invalid channel target")
            with closing(connect_archive(archive)) as db, db:
                db.execute("CREATE TRIGGER refuse_join BEFORE INSERT ON Conversation WHEN NEW.kind='channel' AND NEW.target='#blocked' BEGIN SELECT RAISE(FAIL,'fixture storage failure'); END")
            check(join(cookie, token, "#blocked")[0] == 503, "Failed storage was accepted")
            with closing(connect_archive(archive)) as db, db:
                db.execute("DROP TRIGGER refuse_join")
            ping(irc, conn, "Collector", "rejected-joins")
            check(irc.joins() == baseline, "An invalid or unsaved join reached IRC")

            with ThreadPoolExecutor(max_workers=4) as pool:
                results = list(pool.map(lambda name: joined_id(join(cookie, token, name)),
                                        ("#help", "#Help", "#HELP", "#help")))
            other = results[0]
            check(len(set(results)) == 1 and first != other, results)
            ping(irc, conn, "Collector", "concurrent-joins")
            spellings = [name for name in irc.joins() if name.lower() == "#help"]
            check(len(spellings) == 1, spellings)
            spelling = spellings[0]
            check("joining" in membership(cookie, other).lower() and not available(cookie, other),
                  "Pending join enabled sending")
            irc.send(conn, b":Other!peer@localhost JOIN :#help\r\n")
            ping(irc, conn, "Collector", "other-user-join")
            check(not available(cookie, other), "Someone else's JOIN confirmed our membership")
            irc.send(conn, b":local 473 Collector #HELP :Invite only\r\n")
            eventually(lambda: "invit" in membership(cookie, other).lower(), "Missing channel-specific invite refusal")
            check(available(cookie, first) and not available(cookie, other), "Refusal affected the wrong channel")
            check(joined_id(join(cookie, token, "#help")) == other, "Retry created a new conversation")
            eventually(lambda: len(irc.joins()) == len(baseline) + 2, "Explicit retry did not reach IRC")
            SendingIrc.confirm(irc, conn, "#HELP")
            eventually(lambda: available(cookie, other), "Own JOIN did not release the composer")
            check(joined_id(join(cookie, token, "#Help")) == other, "Joined channel was duplicated")
            peer = Peer(irc, "#help")
            try:
                for channel in (first, other):
                    check(submit_to(cookie, token, channel, uuid.uuid4().hex, "same text") in (200, 202), "Send failed")
                eventually(lambda: len(peer.transcript) == 2, "Peer did not observe both sends")
                check(peer.transcript == [f":Collector!test@localhost PRIVMSG {target} :same text"
                                          for target in ("#send", spelling)], peer.transcript)
                sign_out(cookie)
                check(join(cookie, token, "#signed-out")[0] == 401, "Old session issued a join")
                peer.send("second channel while signed out")
                irc.send(conn, b":Peer!p@localhost PRIVMSG #send :first channel while signed out\r\n")
                ping(irc, conn, "Collector", "unattended")
            finally:
                peer.close()
            irc.held.clear()
            count = len(irc.connections)
            irc.send(conn, b"ERROR :reconnect\r\n")
            eventually(lambda: len(irc.connections) > count and irc.joins().count(spelling) == 3,
                       "Reconnect did not restore the chosen channels", timeout=12)
        with web_server(executable, directory, irc, values) as conn:
            irc.wait("Collector", "JOIN :" + spelling)
            irc.send(conn, b":Peer!p@localhost PRIVMSG #help :after restart\r\n")
            ping(irc, conn, "Collector", "restarted")
            cookie = login(values)
            check_messages(cookie, f"/history?conversation={first}", ["same text", "first channel while signed out"])
            check_messages(cookie, f"/history?conversation={other}",
                           ["same text", "second channel while signed out", "after restart"])
            irc.send(conn, b":local 005 Collector CASEMAPPING=unknown :options\r\n")
            ping(irc, conn, "Collector", "unknown-mapping")
            token = csrf(cookie)
            check(joined_id(join(cookie, token, "#Exact")) != joined_id(join(cookie, token, "#exact")),
                  "Unknown case mapping merged distinct names")
            irc.held.add("#invite")
            invite = joined_id(join(cookie, token, "#invite"))
            irc.wait("Collector", "JOIN :#invite")
            irc.send(conn, b":local FAIL JOIN INVITE_ONLY #invite :An invite is required\r\n")
            eventually(lambda: "refus" in membership(cookie, invite).lower() or "invit" in membership(cookie, invite).lower(),
                       "IRCv3 JOIN refusal did not reach the selected conversation")
    finally:
        irc.close()
    print("PASS: authenticated concurrent joins, own JOIN gate, explicit retry, peer exchange and unattended recovery")


def browser_case(executable, directory, certs, browser_channel):
    irc = JoinIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values):
            peer = Peer(irc, "#browser")
            try:
                env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
                subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser_channel], env=env, check=True, timeout=60)
                check(peer.transcript == [":Collector!test@localhost PRIVMSG #browser :message in new channel"],
                      "Switching channels changed or repeated the send")
            finally:
                peer.close()
    finally:
        irc.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel", help="Exercise the Join form in the named Chromium channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-web-join-") as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        directory = root / "ordinary"
        directory.mkdir()
        ordinary_case(args.executable.resolve(), directory, root)
        if args.browser_channel:
            directory = root / "browser"
            directory.mkdir()
            browser_case(args.executable.resolve(), directory, root, args.browser_channel)
