"""Verify private collection status and interruption context on every history page."""

import argparse
from contextlib import closing
from pathlib import Path
import re
import socket
import sqlite3
import tempfile
import time

from stage1_integration import check
from stage2_integration import eventually, ping, rows
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_history import MessageTable
from stage4_history import earlier
from stage5_collection import (RecoveryIrc, application, prepare, receive, snapshot,
                               wait_state)


def history(cookie, state, path="/history"):
    status, headers, body = request(path=path, cookie=cookie)
    check(status == 200 and headers.get("Cache-Control") == "no-store" and state in body, (status, state, body))
    return body


def interruptions(body):
    section = re.search(r'<section\b[^>]*aria-label="Collection interruptions"[^>]*>(.*?)</section>', body, re.DOTALL)
    check(section is not None, "History is missing the collection interruptions section")
    return re.findall(r"<li\b[^>]*>(.*?)</li>", section[1], re.DOTALL)


def denied(path, cookie=None):
    status, headers, body = request(path=path, cookie=cookie)
    check(status == 303 and headers.get("Location") == "/login" and headers.get("Cache-Control") == "no-store", body)
    check("Collection stopped" not in body and "Collection interruptions" not in body and "<table>" not in body,
          "Anonymous history exposed collection status, gaps or messages")


def send_many(irc, conn, values, start, stop):
    irc.send(conn, b"".join(f":Sender!test@localhost PRIVMSG {values['irc_channel']} :message {index:03}\r\n".encode()
                            for index in range(start, stop)))
    ping(irc, conn, "Collector", f"received-through-{stop}")


def rejoin(irc, values, count):
    irc.hold_joins = True
    irc.resume()
    eventually(lambda: len(irc.connections) == count and
               sum(line == f"JOIN :{values['irc_channel']}" for _, line in irc.frames) == count,
               "Automatic JOIN did not arrive", timeout=9)
    return irc.connections[-1]


def history_case(executable, directory, certificates):
    irc = RecoveryIrc(hold_joins=True)
    values = prepare(executable, directory, irc, certificates, "#history<&>")
    archive = Path(values["data_path"]) / "Archive.db"
    try:
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            body = history(cookie, "Waiting to join the channel for the first time.")
            check(not interruptions(body) and not MessageTable(body).rows, "A first JOIN wait was displayed as an outage")
            irc.release_joins()
            wait_state(values, 1, 0)
            send_many(irc, conn, values, 0, 125)
            before = rows(archive)
            irc.pause()
            first_gap = wait_state(values, 2, 1)[0]
            body = history(cookie, "Collection stopped.")
            older = earlier(body)
            expected = interruptions(body)
            check(len(expected) == 1 and "Not yet resumed." in expected[0] and "UTC" in expected[0], expected)
            check(interruptions(history(cookie, "Collection stopped.", older)) == expected,
                  "An open interruption disappeared on the earlier page")
            denied("/history")
            denied(older)
            conn = rejoin(irc, values, 2)
            check(interruptions(history(cookie, "Collection stopped.")) == expected,
                  "Registration without own JOIN hid the open interruption")
            irc.release_joins()
            wait_state(values, 1, 1)
            ping(irc, conn, "Collector", "joined-without-new-message")
            irc.pause()
            gaps = wait_state(values, 2, 2)
            check(gaps[0][1] == gaps[1][1] == first_gap[1], "Consecutive outages changed the message anchor")
            body = history(cookie, "Collection stopped.")
            expected = interruptions(body)
            check(len(expected) == 2 and "Resumed:" in expected[0] and "Not yet resumed." in expected[1], expected)
            check(interruptions(history(cookie, "Collection stopped.", older)) == expected,
                  "A page boundary lost closed or open intervals with the same anchor")
            sign_out(cookie)
            denied(older, cookie)
            cookie = login(values)
            check(interruptions(history(cookie, "Collection stopped.")) == expected,
                  "Later sign-in lost the interruption")
            conn = rejoin(irc, values, 3)
            irc.release_joins()
            wait_state(values, 1, 2)
            send_many(irc, conn, values, 125, 225)
            body = history(cookie, "Collecting messages.")
            expected = interruptions(body)
            check(len(expected) == 2 and all("Resumed:" in gap and "Not yet resumed." not in gap for gap in expected), expected)
            links = re.findall(r'<a href="([^"]+)">Messages before this interruption</a>', body)
            check(links == [f"/history?before={first_gap[1] + 1}"] * 2, "Gap links lost the last pre-gap message")
            context = history(cookie, "Collecting messages.", links[0])
            check(MessageTable(context).rows[-1][2] == "message 124", "Gap context omitted its preceding message")
            path = earlier(body)
            complete = MessageTable(body).rows
            while path:
                page = history(cookie, "Collecting messages.", path)
                check(interruptions(page) == expected, "An interruption disappeared across a 100-message page boundary")
                complete = MessageTable(page).rows + complete
                path = earlier(page)
            check([row[2] for row in complete] == [f"message {index:03}" for index in range(225)], "Gap display disturbed pagination")
            receive(irc, conn, values, "D")
            check([row[2] for row in MessageTable(history(cookie, "Collecting messages.")).rows].count("D") == 1,
                  "Post-gap D was lost or duplicated")
            check(rows(archive)[:125] == before, "Status display changed existing archive IDs or fields")
        irc.hold_joins = True
        with web_server(executable, directory, irc, values):
            denied("/history", cookie)
            cookie = login(values)
            body = history(cookie, "Collection stopped.")
            check(len(interruptions(body)) == 3 and "Not yet resumed." in interruptions(body)[-1],
                  "Restart lost the clean offline interval")
            irc.release_joins()
            wait_state(values, 1, 3)
            check(all("Resumed:" in gap for gap in interruptions(history(cookie, "Collecting messages."))),
                  "Restart did not close the offline interval on own JOIN")
    finally:
        irc.close()
    print("PASS: private waiting/collecting/stopped status, outage history, repeated anchored intervals, all pages, later sign-in and restart")


def uncertain_case(executable, directory, certificates):
    irc = RecoveryIrc()
    values = prepare(executable, directory, irc, certificates)
    try:
        with application(executable, directory, values, clean_exit=False) as process:
            irc.wait("Collector", f"JOIN :{values['irc_channel']}")
            receive(irc, irc.connections[-1], values, "before-crash")
            process.kill()
            process.wait(timeout=5)
        irc.hold_joins = True
        with web_server(executable, directory, irc, values):
            body = history(login(values), "Collection stopped.")
            gap = interruptions(body)[0]
            check("Last confirmed activity:" in gap and "The interruption time is unknown." in gap and "Not yet resumed." in gap,
                  "An unclean exit was presented as an exactly timed disconnect")
            irc.release_joins()
            wait_state(values, 1, 1)
            check("The interruption time is unknown." in interruptions(history(login(values), "Collecting messages."))[0],
                  "Re-entry discarded the uncertain start")
    finally:
        irc.close()
    print("PASS: last confirmed activity and unknown crash interruption time remain explicit before and after re-entry")


def boundary_case(executable, directory, certificates):
    irc = RecoveryIrc()
    values = prepare(executable, directory, irc, certificates)
    archive = Path(values["data_path"]) / "Archive.db"
    key = (values["user_id"], values["irc_server_name"], values["irc_channel"])
    try:
        with web_server(executable, directory, irc, values) as conn:
            ping(irc, conn, "Collector", "before-boundary-fixture")
            now = int(time.time())
            with closing(sqlite3.connect(archive)) as db:
                db.execute("INSERT INTO Log(idx,userId,serverName,channel,logTime,nickname,logType,message) VALUES(?,?,?,?,?,?,?,?)", (2 ** 63 - 1, *key, now, "Sender", 5, "maximum ID message"))
                for anchor in (0, 2 ** 63 - 1):
                    db.execute("INSERT INTO CollectionGap (userId,serverName,channel,afterMessageId,stoppedAt,resumedAt,uncertainStart)"
                               " VALUES(?,?,?,?,?,?,0)", (*key, anchor, now - 1, now))
                for changed in (("other", key[1], key[2]), (key[0], "other", key[2]), (key[0], key[1], "#other")):
                    db.execute("INSERT INTO CollectionGap (userId,serverName,channel,afterMessageId,stoppedAt,resumedAt,uncertainStart)"
                               " VALUES(?,?,?,?,?,?,0)", (*changed, 0, 946684800, 946684801))
                db.commit()
            cookie = login(values)
            body = history(cookie, "Collecting messages.")
            gaps = interruptions(body)
            check(len(gaps) == 2 and "Before the first archived message." in gaps[0] and "2000-01-01" not in body,
                  "Gap scope isolation or empty anchor failed")
            check('href="/history">Messages before this interruption</a>' in gaps[1] and "9223372036854775808" not in body,
                  "The maximum ID gap link overflowed")
            check("maximum ID message" in body and "before=0" not in body, "Extreme boundary lost its message")
            denied("/history?before=9223372036854775807")
    finally:
        irc.close()
    print("PASS: zero/maximum signed ID anchors, preceding-message context and user/server/channel gap isolation")


def unavailable_status_case(executable, directory, certificates):
    irc = RecoveryIrc(hold_joins=True)
    values = prepare(executable, directory, irc, certificates)
    archive = Path(values["data_path"]) / "Archive.db"
    try:
        with web_server(executable, directory, irc, values) as conn:
            with closing(sqlite3.connect(archive)) as db:
                db.execute("CREATE TRIGGER block_state BEFORE UPDATE ON CollectionState"
                           " BEGIN SELECT RAISE(FAIL, 'injected collection-state failure'); END")
                db.commit()
            irc.release_joins()
            ping(irc, conn, "Collector", "after-unavailable-state")
            cookie = login(values)
            history(cookie, "Collection status is unavailable. Check the server logs.")
            with closing(sqlite3.connect(archive)) as db:
                db.execute("DROP TRIGGER block_state")
                db.commit()
            receive(irc, conn, values, "after-state-recovery")
            wait_state(values, 1, 0)
            body = history(cookie, "Collecting messages.")
            check([row[2] for row in MessageTable(body).rows] == ["after-state-recovery"],
                  "A status-write failure stopped later collection")
    finally:
        irc.close()
    print("PASS: failed status storage is shown as unavailable and recovers on subsequent channel receipt")


def delayed_gap_case(executable, directory, certificates):
    irc = RecoveryIrc()
    values = prepare(executable, directory, irc, certificates)
    archive = Path(values["data_path"]) / "Archive.db"
    try:
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            receive(irc, conn, values, "before")
            preceding = rows(archive)[-1][0]
            with closing(sqlite3.connect(archive)) as db:
                db.execute("CREATE TRIGGER block_gap BEFORE INSERT ON CollectionGap"
                           " BEGIN SELECT RAISE(FAIL, 'temporarily unavailable'); END")
                db.commit()
                irc.pause()
                conn = rejoin(irc, values, 2)
                before_rejoin = int(time.time())
                irc.release_joins()
                receive(irc, conn, values, "during-storage-failure")
                after_rejoin = int(time.time())
                body = history(cookie, "Collection status is unavailable.")
                check("during-storage-failure" in body, "A gap write error suppressed received messages")
                eventually(lambda: int(time.time()) > after_rejoin, "Clock did not advance")
                db.execute("DROP TRIGGER block_gap")
                db.commit()
            body = history(cookie, "Collecting messages.")
            gaps = wait_state(values, 1, 1)
            _, anchor, stopped, resumed, uncertain = gaps[0]
            check(anchor == preceding and stopped <= before_rejoin <= resumed <= after_rejoin and not uncertain, gaps)
            check(len(interruptions(body)) == 1, "Refreshing did not restore the original interval")
            receive(irc, conn, values, "after")
            check(snapshot(values)[1] == gaps, "A later message duplicated the recovered gap")
    finally:
        irc.close()
    print("PASS: failed outage writes retain original bounds and anchor while subsequent messages are archived")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-stage5-history-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, run in (("history", history_case), ("uncertain", uncertain_case), ("boundary", boundary_case),
                          ("unavailable-status", unavailable_status_case), ("delayed-gap", delayed_gap_case)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)


if __name__ == "__main__":
    main()
