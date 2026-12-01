"""Exercise write-only NickServ settings and the per-connection gate before keyed JOIN."""

import argparse
from contextlib import closing, suppress
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
from uuid import uuid4

from channel_part import state
from channel_routing import response_json
from keyed_join import check_logs, no_keys
from multiple_servers import Network, join_dev
from server_connections import checked_control
from server_retry import retry
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, web_server
from stage3_history import prepare
from stage5_collection import application
from stage5_reconnect import expect_status, wait_https


class NickServNetwork(Network):
    assigned = None

    def send(self, conn, data):
        if self.assigned and data.startswith(b":local 001 "):
            self.names[conn] = self.assigned
            data = f":local 001 {self.assigned} :Welcome\r\n".encode()
        super().send(conn, data)


def run(executable, directory, browser):
    secret, replacement, transport, channel_key = (uuid4().hex for _ in range(4))
    secrets = [secret, replacement, transport, channel_key]
    with closing(NickServNetwork()) as a, closing(Network()) as b:
        values = prepare(executable, directory, a, directory, "#send")
        values["irc_connect_timeout_sec"] = "5"
        archive = Path(values["data_path"]) / "Archive.db"
        key = values["irc_server_name"]

        def profile():
            return next(p for p in response_json(cookie, "/unread?settings=1")["server_names"] if p["key"] == key)

        def edit(account, password, **extra):
            saved = profile()
            fields = dict(server=key, csrf=token, **saved["settings"])
            if fields.pop("tls") == "1":
                fields["tls"] = "1"
            fields.update(nickserv_account=account, original_nickserv_account=saved["nickserv_account"],
                          nickserv_revision=saved["nickserv_revision"], nickserv_password=password)
            fields.update(extra)
            return request("POST", "/server/edit", fields, cookie)[0]

        def since(start, prefix):
            return [line for _, line in a.frames[start:] if line.startswith(prefix)]

        def pending(start, credentials):
            expected = ["PRIVMSG NickServ :IDENTIFY " + credentials]
            eventually(lambda: since(start, "PRIVMSG NickServ ") == expected, "Missing per-attempt IDENTIFY")
            expect_status(cookie, key, "connecting", "NickServ")
            check(not since(start, "JOIN "), "JOIN preceded identification")
            return a.connections[-1]

        def reply(conn, *lines):
            a.send(conn, ("\r\n".join(lines) + "\r\n").encode())

        def joined(start, conn, nickname):
            ping(a, conn, nickname, uuid4().hex)
            eventually(lambda: len(since(start, "JOIN ")) >= 2, "Saved JOINs did not follow identification")
            check(sorted(since(start, "JOIN ")) == sorted(["JOIN :#send", "JOIN #dev :" + channel_key]),
                  "Unexpected JOIN target, key or count")
            check(len(since(start, "PRIVMSG NickServ ")) == 1, "Repeated IDENTIFY on one registration")
            expect_status(cookie, key, "connected")

        with web_server(executable, directory, a, values):
            cookie = login(values)
            token = csrf(cookie)
            dev = join_dev(cookie, token, key, channel_key)
            state(cookie, dev, "Joined")
            check(not since(0, "PRIVMSG NickServ "), "Fresh profile identified without a password")
            subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser, str(b.port)],
                           env=dict(os.environ, SUDA_TEST_SESSION=cookie, SUDA_TEST_SECRET=secret), check=True, timeout=60)
            profiles = response_json(cookie, "/unread?settings=1")["server_names"]
            other = next(p["key"] for p in profiles if p["name"] == "Network B")
            checked_control(cookie, token, other, "connect")
            other_dev = join_dev(cookie, token, other, "")
            state(cookie, other_dev, "Joined")

            for invalid in ("bad token", "bad\r\nline", "x" * 510):
                check(edit("MyAccount", invalid) == 400, "Invalid NickServ token accepted")
            check(edit("OriginalAccount", secret) == 303, "Could not save NickServ credentials")
            check(edit("MyAccount", "", server_password=transport, password_revision=profile()["password_revision"]) == 303,
                  "Could not keep the NickServ password while editing the account and server password")
            check(not since(0, "PRIVMSG NickServ "), "Saving settings reran live authentication")

            checked_control(cookie, token, key, "stop")
            start = len(a.frames)
            checked_control(cookie, token, key, "connect")
            conn = pending(start, "MyAccount " + secret)
            check(since(start, "PASS ") == ["PASS :" + transport], "Server password was not isolated from IDENTIFY")
            reply(conn, ":local 001 Collector :Repeated welcome", ":Peer!x@local NOTICE Collector :You are now identified for MyAccount.",
                  ":NickServ!s@local NOTICE OtherNick :You are now identified for MyAccount.",
                  ":NickServ!s@local NOTICE Collector :You are now identified for Wrong.",
                  ":local 900 Collector Collector!x@local Wrong :Logged in", ":local 900 OtherNick x MyAccount :Logged in",
                  ":local 900 Collector OtherNick!x@local MyAccount :Logged in",
                  ":Peer!x@local 900 Collector Collector!x@local MyAccount :Logged in",
                  ":NickServ!s@local NOTICE Collector :Ignored " + secret,
                  ":Collector!x@local PRIVMSG NickServ :IDENTIFY MyAccount " + secret,
                  ":local 400 Collector :Unrecognized service response " + secret)
            ping(a, conn, "Collector", "wrong-replies")
            check(not since(start, "JOIN "), "Unrelated replies released membership")
            b.send(b.connections[-1], b":Peer!x@local PRIVMSG #dev :during identification\r\n")
            eventually(lambda: "during identification" in request(path="/history?conversation=" + other_dev, cookie=cookie)[2],
                       "B stopped collecting while A waited")
            ok = ":NickServ!s@local NOTICE Collector :You are now identified for \x02myaccount\x02."
            reply(conn, ok, ok)
            joined(start, conn, "Collector")

            checked_control(cookie, token, key, "stop")
            start = len(a.frames)
            checked_control(cookie, token, key, "connect")
            old = pending(start, "MyAccount " + secret)
            checked_control(cookie, token, key, "stop")
            expect_status(cookie, key, "stopped")
            check(not since(start, "JOIN "), "Stop released JOINs")
            start = len(a.frames)
            checked_control(cookie, token, key, "connect")
            conn = pending(start, "MyAccount " + secret)
            with suppress(OSError):  # The stopped socket may already have been closed by the fixture.
                reply(old, ok)
            ping(a, conn, "Collector", "after-stop")
            check(not since(start, "JOIN "), "A stopped attempt released the replacement's JOINs")
            reply(conn, ":NickServ!s@local NOTICE Collector :Invalid password for MyAccount.")
            denied = expect_status(cookie, key, "needs_attention", "refused")
            check(not since(start, "JOIN "), "Refusal released JOINs")
            a.assigned = "AssignedNick"
            check(edit("", replacement) == 303, "Could not correct the credentials")
            start = len(a.frames)
            check(retry(cookie, token, key, denied["retry_token"])[0] == 303, "Refusal could not be retried")
            conn = pending(start, replacement)
            reply(conn, ":local 900 AssignedNick x Collector :Logged in")
            timed = expect_status(cookie, key, "needs_attention", "timed out")
            check(not since(start, "JOIN "), "Timeout released JOINs")
            start = len(a.frames)
            check(retry(cookie, token, key, timed["retry_token"])[0] == 303, "Timeout could not be retried")
            conn = pending(start, replacement)
            reply(conn, ":local 900 AssignedNick AssignedNick!x@local AssignedNick :Logged in")
            joined(start, conn, "AssignedNick")
            no_keys([request(path=path, cookie=cookie)[2] for path in
                     ("/servers", "/unread?settings=1", "/history", "/history?conversation=" + dev)], secrets)
            check(len(b.connections) == 1 and not any(line.startswith("PRIVMSG NickServ ") for _, line in b.frames),
                  "B used another profile's credentials or reconnected")
        check_logs(directory, secrets)

        start = len(a.frames)
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            conn = pending(start, replacement)
            reply(conn, ":NickServ!s@local NOTICE AssignedNick :You are now logged in as AssignedNick.")
            joined(start, conn, "AssignedNick")
            with closing(sqlite3.connect(archive)) as db:
                no_keys((str(row) for row in db.execute("SELECT * FROM Log")), secrets)
                check(db.execute("SELECT COUNT(*) FROM OutgoingSubmission").fetchone() == (0,),
                      "NickServ traffic appeared in outgoing chat history")
        check_logs(directory, secrets)
    print("PASS: NickServ editing, account confirmation, gated keyed JOIN, refusal, timeout, Stop, Retry, restart and isolation")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-nickserv-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        run(args.executable.resolve(), directory, args.browser_channel)
