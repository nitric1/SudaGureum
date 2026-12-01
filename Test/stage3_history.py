"""Verify authenticated recent history, browser-away collection and persistence."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from html import escape
from html.parser import HTMLParser
from pathlib import Path
import socket
import sqlite3
import tempfile
import time

from stage1_integration import check, config_text, write_config
from stage2_integration import MappingIrc, eventually, ping, rows, sender
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_setup import PASSWORD, setup


class MessageTable(HTMLParser):
    def __init__(self, body):
        super().__init__(convert_charrefs=True)
        self.rows = []
        self.row = None
        self.cell = None
        self.in_outcome = False
        self.feed(body)

    def handle_starttag(self, tag, attributes):
        if tag == "tr":
            self.row = []
        elif tag == "td":
            self.cell = ""
        elif tag == "p" and "data-submission-id" in dict(attributes):
            self.in_outcome = True

    def handle_data(self, data):
        if self.cell is not None and not self.in_outcome:
            self.cell += data

    def handle_endtag(self, tag):
        if tag == "p":
            self.in_outcome = False
        if tag == "td":
            self.row.append(self.cell)
            self.cell = None
        elif tag == "tr":
            if self.row:
                self.rows.append(self.row)
            self.row = None


def history(cookie, expected, path="/history"):
    status, headers, body = request(path=path, cookie=cookie)
    check(status == 200 and headers.get("Cache-Control") == "no-store", (status, headers, body))
    check(headers.get("Content-Type") == "text/html; charset=UTF-8", headers)
    parsed = MessageTable(body).rows
    check([tuple(row[1:]) for row in parsed] == expected, (parsed, expected))
    check(all(len(row) == 3 and len(row[0]) == 19 for row in parsed), "Missing receipt timestamps")
    check('href="/history"' in body and 'action="/logout"' in body, "Refresh/sign-out entry point is missing")
    for nickname, message in expected:
        escaped_body = body.replace("&apos;", "&#39;")
        check(escape(nickname, quote=True).replace("&#x27;", "&#39;") in escaped_body, "Nickname was not escaped")
        check(escape(message, quote=True).replace("&#x27;", "&#39;") in escaped_body, "Message was not escaped")
    return parsed, body


def denied(cookie=None):
    for path in ("/history", "/history?user_id=other&server=elsewhere&channel=%23private"):
        status, headers, body = request(path=path, cookie=cookie)
        check(status == 303 and headers.get("Location") == "/login", (status, headers, body))
        check(headers.get("Cache-Control") == "no-store" and "<table>" not in body, "Anonymous history leaked/cached data")


def prepare(executable, directory, irc, certificate_directory, channel):
    values = config_text(directory, irc.port, False, "Collector", channel)
    values.update(ssl_certificate_file=str(certificate_directory / "cert.pem"),
                  ssl_private_key_file=str(certificate_directory / "key.pem"))
    write_config(directory / "test.conf", values)
    check(setup(executable, directory, PASSWORD + "\n" + PASSWORD + "\n").returncode == 0, "Setup failed")
    return values


def restart_history_case(executable, directory, certificates):
    irc = MappingIrc()
    values = prepare(executable, directory, irc, certificates, "#history<&>")
    archive = Path(values["data_path"]) / "Archive.db"
    expected = [("Alice", "A: before first sign-in"), ("Nick<>&\"'", "B: <script>alert('x')</script> & \"quotes\" \uad6c\ub984")]
    try:
        with web_server(executable, directory, irc, values) as conn:
            # Receive A/B through IRC before making the first HTTPS request.
            for nickname, message in expected:
                with sender(irc, nickname) as send:
                    send(values["irc_channel"], message)
            eventually(lambda: len(rows(archive)) == 2, "A/B were not archived")
            denied()
            denied("__Host-SudaGureumSession=" + "0" * 64)
            cookie_a = login(values)
            before, body = history(cookie_a, expected, "/")
            check("<script>" not in body and "#history&lt;&amp;&gt;" in body, "HTML was interpreted as markup")
            cookie_b = login(values)
            sign_out(cookie_a)
            denied(cookie_a)
            history(cookie_b, expected)
            sign_out(cookie_b)
            # No browser is active while C is received.
            with sender(irc, "Carol") as send:
                send(values["irc_channel"], "C: while signed out")
                send(values["irc_nickname"], "private message must not appear")
                send("#elsewhere", "another channel must not appear")
            eventually(lambda: len(rows(archive)) == 3, "C was not archived while signed out")
            denied(cookie_b)
            expected.append(("Carol", "C: while signed out"))
            cookie_c = login(values)
            complete, _ = history(cookie_c, expected)
            check(complete[:2] == before, "Refreshing changed A/B metadata")
            for parameter in ("user_id=other", "server=other", "channel=%23elsewhere", "before=invalid"):
                status, headers, body = request(path="/history?" + parameter, cookie=cookie_c)
                check(status == 400 and "<table>" not in body and headers.get("Cache-Control") == "no-store",
                      "A request selected history outside the configured keys")
            snapshot = rows(archive)
            ping(irc, conn, values["irc_nickname"], "after-history-and-signout")
        with web_server(executable, directory, irc, values):
            denied(cookie_c)
            after, _ = history(login(values), expected)
            check(after == complete and rows(archive) == snapshot, "Restart changed the displayed or stored archive")
    finally:
        irc.close()
    print("PASS: A/B before first sign-in, C while signed out, escaping, session isolation, no anonymous history, refresh and restart")


def action_history_case(executable, directory, certificates):
    irc = MappingIrc()
    values = prepare(executable, directory, irc, certificates, "#actions")
    archive = Path(values["data_path"]) / "Archive.db"
    nickname = "Nick<>&\"'"
    # Explicit wire/display pairs also cover command boundaries and empty actions.
    cases = [
        ("\x01ACTION waves\x01", f"* {nickname} waves"),
        ("\x01ACTION <script>alert('x')</script> & \"구름\"\x01",
         f"* {nickname} <script>alert('x')</script> & \"구름\""),
        ("\x01aCtIoN waves\x01", f"* {nickname} waves"),
        ("\x01ACTION split message", f"* {nickname} split message"),
        ("\x01ACTION\x01", f"* {nickname}"),
        ("\x01ACTION \x01", f"* {nickname} "),
        ("\x01ACTION  spaced  \x01", f"* {nickname}  spaced  "),
        ("ACTION waves", "ACTION waves"),
        ("ACTION waves\x01", "ACTION waves\x01"),
        ("\x01ACTIONABLE waves\x01", "\x01ACTIONABLE waves\x01"),
        ("\x01VERSION\x01", "\x01VERSION\x01"),
        ("prefix \x01ACTION waves\x01", "prefix \x01ACTION waves\x01"),
        ("\x01ACTION waves\x01suffix", "\x01ACTION waves\x01suffix"),
        ("\x01", "\x01"),
        ("\x01\x01", "\x01\x01"),
    ]
    expected = [(nickname, displayed) for _, displayed in cases]
    try:
        with web_server(executable, directory, irc, values):
            with sender(irc, nickname) as send:
                for original, _ in cases:
                    send(values["irc_channel"], original)
            eventually(lambda: len(rows(archive)) == len(cases), "ACTION messages were not archived")
            snapshot = rows(archive)
            check([row[5:] for row in snapshot] == [(nickname, 5, raw) for raw, _ in cases],
                  "ACTION collection changed original bodies or message types")
            cookie = login(values)
            before, body = history(cookie, expected)
            check(body.count("<em>") == 7 and "<script>" not in body,
                  "ACTION formatting or HTML escaping is incorrect")
            history(cookie, expected)
            check(rows(archive) == snapshot, "Displaying actions rewrote the archive")
        # Existing archive bodies must render identically without a migration.
        with web_server(executable, directory, irc, values):
            after, _ = history(login(values), expected)
            check(after == before and rows(archive) == snapshot, "Restart changed ACTION history")
    finally:
        irc.close()
    print("PASS: ACTION emotes, plain text/other CTCP distinction, escaping, original storage, refresh and restart")


def empty_and_recent_case(executable, directory, certificates):
    irc = MappingIrc()
    values = prepare(executable, directory, irc, certificates, "#empty")
    archive = Path(values["data_path"]) / "Archive.db"
    try:
        with web_server(executable, directory, irc, values) as conn:
            ping(irc, conn, values["irc_nickname"], "before-anonymous-storage-lock")
            # Collection has opened the database. Anonymous history must not read it.
            with closing(sqlite3.connect(archive)) as db:
                db.execute("BEGIN EXCLUSIVE")
                denied()
                db.rollback()
            cookie = login(values)
            _, body = history(cookie, [])
            check("No messages have been received" in body, "Empty history has no explanation")
            expected = [("Sender", f"recent {index:03}") for index in range(105)]
            # Exercise reads concurrently with the real IRC insert path.
            with ThreadPoolExecutor(max_workers=4) as executor:
                reads = [executor.submit(request, path="/history", cookie=cookie) for _ in range(12)]
                with sender(irc, "Sender") as send:
                    for _, message in expected:
                        send(values["irc_channel"], message)
                for read in reads:
                    status, _, page = read.result()
                    check(status == 200, "A read failed during collection")
                    messages = [row[2] for row in MessageTable(page).rows]
                    check(messages == sorted(set(messages)), "A concurrent read duplicated or reordered messages")
            eventually(lambda: len(rows(archive)) == len(expected), "Recent messages were not archived once")
            history(cookie, expected[-100:])
            # Mixed existing archives must filter ordinary messages before the recent LIMIT.
            with closing(sqlite3.connect(archive)) as db:
                insert = "INSERT INTO Log(userId,serverName,channel,logTime,nickname,logType,message) VALUES(?,?,?,?,?,?,?)"
                now = int(time.time())
                for index in range(120):
                    db.execute(insert, (values["user_id"], values["irc_server_name"], values["irc_channel"], now,
                                        "NoticeSender", 4, f"NOTICE_EXCLUDED_{index}"))
                for user, server, channel in (("other owner", values["irc_server_name"], values["irc_channel"]),
                                              (values["user_id"], "other server", values["irc_channel"]),
                                              (values["user_id"], values["irc_server_name"], "#other")):
                    db.execute(insert, (user, server, channel, now, "Other", 5, "PRIVATE_OTHER_HISTORY"))
                db.commit()
            _, body = history(cookie, expected[-100:])
            check("NOTICE_EXCLUDED" not in body and "PRIVATE_OTHER_HISTORY" not in body, "Mixed archive records leaked")
            ping(irc, conn, values["irc_nickname"], "after-concurrent-history")
    finally:
        irc.close()
    print("PASS: no anonymous archive read, empty state, latest 100 in receipt order, concurrent receive/read and mixed-archive filtering")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-history-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, case in (("restart-a", restart_history_case), ("restart-b", restart_history_case),
                           ("empty-recent", empty_and_recent_case), ("actions", action_history_case)):
            directory = root / name
            directory.mkdir()
            case(args.executable.resolve(), directory, root)


if __name__ == "__main__":
    main()
