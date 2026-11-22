"""Verify authenticated earlier pages, stable boundaries and refresh over HTTPS."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path
import re
import socket
import sqlite3
import tempfile
import time

from stage1_integration import check
from stage2_integration import MappingIrc, eventually, ping, rows, sender
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_history import history, MessageTable, prepare


def earlier(body):
    links = re.findall(r'<a href="(/history\?before=([0-9]+))">Earlier messages</a>', body)
    check(len(links) <= 1, "Earlier-page links are ambiguous")
    return links[0][0] if links else None


def denied(path, cookie=None):
    status, headers, body = request(path=path, cookie=cookie)
    check(status == 303 and headers.get("Location") == "/login" and headers.get("Cache-Control") == "no-store",
          (status, headers, body))
    check("<table>" not in body and "message 000" not in body, "Signed-out earlier access revealed history")


def invalid_boundaries(cookie):
    for query in ("before", "before=", "before=0", "before=-1", "before=+1", "before=%2B1",
                  "before=%201", "before=1%20", "before=1.0", "before=1e2", "before=0x10",
                  "before=1x", "before=%00", "before=%EF%BC%91", "before=9223372036854775808",
                  "before=" + "9" * 256, "before=1&before=2", "before=1;BEFORE=2",
                  "before=1&user_id=other", "server=other", "channel=%23other", "unknown=1"):
        status, headers, body = request(path="/history?" + query, cookie=cookie)
        check(status == 400 and headers.get("Cache-Control") == "no-store" and "<table>" not in body,
              (query, status, headers, body))
        check('href="/history">Refresh to latest</a>' in body, "An invalid link has no way back to history")


def pagination_case(executable, directory, certificates):
    irc = MappingIrc()
    values = prepare(executable, directory, irc, certificates, "#pages<&>")
    archive = Path(values["data_path"]) / "Archive.db"
    original = [("Sender", f"message {index:03}") for index in range(225)]
    original[110] = ("Sender", "\x01ACTION waves <&>\x01")
    expected = original.copy()
    expected[110] = ("Sender", "* Sender waves <&>")
    try:
        with web_server(executable, directory, irc, values) as conn:
            ping(irc, conn, values["irc_nickname"], "before-anonymous-storage-lock")
            with closing(sqlite3.connect(archive)) as db:
                db.execute("BEGIN EXCLUSIVE")
                denied("/history?before=1")
                db.rollback()
            with sender(irc, "Sender") as send:
                for _, message in original:
                    send(values["irc_channel"], message)
            eventually(lambda: len(rows(archive)) == len(expected), "Messages were not archived exactly once")
            snapshot = rows(archive)
            check([(row[5], row[7]) for row in snapshot] == original, "Collection rewrote message bodies")
            cookie = login(values)
            latest, body = history(cookie, expected[-100:])
            middle_path = earlier(body)
            check(middle_path == f"/history?before={snapshot[-100][0]}", "Latest boundary is not its earliest message ID")
            # New real IRC traffic arrives while the existing older-page URL is read.
            with ThreadPoolExecutor(max_workers=4) as executor:
                reads = [executor.submit(request, path=middle_path, cookie=cookie) for _ in range(12)]
                with sender(irc, "NewSender") as send:
                    send(values["irc_channel"], "arrived during pagination")
                for read in reads:
                    status, headers, page = read.result()
                    check(status == 200 and headers.get("Cache-Control") == "no-store", "Concurrent earlier request failed")
                    check([tuple(row[1:]) for row in MessageTable(page).rows] == expected[25:125],
                          "A concurrent arrival shifted the older page")
            eventually(lambda: len(rows(archive)) == 226, "The concurrent arrival was not archived")
            middle, body = history(cookie, expected[25:125], middle_path)
            check("<em>* Sender waves &lt;&amp;&gt;</em>" in body, "An older ACTION message lost display formatting")
            first_path = earlier(body)
            check(first_path == f"/history?before={snapshot[25][0]}", "Middle boundary omitted or repeated its first ID")
            first, body = history(cookie, expected[:25], first_path)
            check(earlier(body) is None, "A short last page offers a redundant earlier request")
            check([tuple(row[1:]) for row in first + middle + latest] == expected,
                  "Reading all pages lost, duplicated or reordered messages")
            _, empty = history(cookie, [], f"/history?before={snapshot[0][0]}")
            check("No earlier messages" in empty and earlier(empty) is None, "The oldest boundary lacks an empty state")
            refreshed, _ = history(cookie, (expected + [("NewSender", "arrived during pagination")])[-100:])
            check(len(refreshed) == 100, "Refresh did not return to the latest page")
            invalid_boundaries(cookie)
            history(cookie, expected[:25], f"/history?before=000{snapshot[25][0]}")
            sign_out(cookie)
            denied(middle_path, cookie)
            denied(first_path, cookie)
            denied("/history?before=invalid", cookie)
            ping(irc, conn, values["irc_nickname"], "after-pagination")
            check(rows(archive)[:225] == snapshot, "Reading history changed original archive fields")
        with web_server(executable, directory, irc, values):
            denied(middle_path, cookie)
            cookie = login(values)
            history(cookie, expected[25:125], middle_path)
            history(cookie, expected[:25], first_path)
    finally:
        irc.close()
    print("PASS: 225 real IRC messages, complete pages, concurrent arrival, ACTION, refresh, invalid boundaries, sign-out and restart")


def existing_archive_case(executable, directory, certificates, count):
    irc = MappingIrc()
    values = prepare(executable, directory, irc, certificates, "#existing")
    archive = Path(values["data_path"]) / "Archive.db"
    archive.parent.mkdir(exist_ok=True)
    same_second = int(time.time()) - 60
    expected = [("Sender", f"message {index:03}") for index in range(count)]
    ids = []
    with closing(sqlite3.connect(archive)) as db:
        db.execute("CREATE TABLE Log(idx INTEGER PRIMARY KEY AUTOINCREMENT,userId TEXT NOT NULL,"
                   "serverName TEXT NOT NULL,channel TEXT NOT NULL,logTime INTEGER NOT NULL,"
                   "nickname TEXT,logType INTEGER NOT NULL,message TEXT)")
        insert = "INSERT INTO Log VALUES(?,?,?,?,?,?,?,?)"
        next_id = 2 ** 31
        for nickname, message in expected:
            next_id += 7
            ids.append(next_id)
            db.execute(insert, (next_id, values["user_id"], values["irc_server_name"], values["irc_channel"],
                                same_second, nickname, 5, message))
            for user, server, channel, kind in ((values["user_id"], values["irc_server_name"], values["irc_channel"], 4),
                                                ("other", values["irc_server_name"], values["irc_channel"], 5),
                                                (values["user_id"], "other", values["irc_channel"], 5),
                                                (values["user_id"], values["irc_server_name"], "#other", 5)):
                next_id += 1
                db.execute(insert, (next_id, user, server, channel, same_second, "Excluded", kind, "excluded history"))
        db.commit()
    try:
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            complete = []
            path = "/history"
            end = count
            page_sizes = []
            while path:
                start = max(0, end - 100)
                page, body = history(cookie, expected[start:end], path)
                page_sizes.append(len(page))
                check(all(row[0] == time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(same_second)) for row in page),
                      "Same-second receipt metadata changed")
                complete = page + complete
                path = earlier(body)
                check(path == (f"/history?before={ids[start]}" if start > 0 else None),
                      "A boundary is incorrect or an exact last page offers another link")
                end = start
            check([tuple(row[1:]) for row in complete] == expected, "Same-second mixed history has omissions or duplicates")
            check(page_sizes == ([100, 100] if count == 200 else [100, 100, 1]), page_sizes)
            history(cookie, expected[-100:], "/history?before=9223372036854775807")
            history(cookie, [], "/history?before=1")
            history(cookie, [], "/history?before=%31")
    finally:
        irc.close()
    print(f"PASS: existing mixed archive, sparse 64-bit IDs, {count} same-second messages and exact/short final page")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-stage4-history-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, case in (("pagination", pagination_case),
                           ("exact", lambda exe, directory, certs: existing_archive_case(exe, directory, certs, 200)),
                           ("short", lambda exe, directory, certs: existing_archive_case(exe, directory, certs, 201))):
            directory = root / name
            directory.mkdir()
            case(args.executable.resolve(), directory, root)


if __name__ == "__main__":
    main()
