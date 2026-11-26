"""Exercise persisted unread counts and read acknowledgements with loopback IRC and HTTPS."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import tempfile
import uuid

from channel_join import join, joined_id
from channel_part import part, state
from channel_routing import submit_to
from stage1_integration import certificate, check
from stage1_send import Peer, SendingIrc, completed, csrf, submit
from stage2_integration import eventually, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


def counts(cookie, path="/channels"):
    status, _, page = request(path=path, cookie=cookie)
    check(status == 200, (path, status))
    return dict(re.findall(r'data-unread-channel="([0-9]+)" data-count="([0-9]+)"', page))


def acknowledge(cookie, token, channel, displayed):
    return request("POST", "/read", {"channel": channel, "displayed": displayed, "csrf": token}, cookie)


def row_id(archive, text):
    with closing(sqlite3.connect(archive)) as db:
        return str(db.execute("SELECT idx FROM Log WHERE message=?", (text,)).fetchone()[0])


def protocol_case(executable, directory, certs):
    irc = SendingIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            first = joined_id(join(cookie, token, "#send"))
            other = joined_id(join(cookie, token, "#help"))
            state(cookie, other, "Joined")
            check(counts(cookie) == {first: "0", other: "0"}, "Fresh counts were not zero")
            check(request(path="/unread?channel=999", cookie=cookie)[0] == 400, "Unread endpoint accepted an unexpected scope")
            with closing(sqlite3.connect(archive)) as db, db:
                foreign = 2**53 + 19
                insert = "INSERT INTO Log(idx,userId,serverName,channel,logTime,nickname,logType,message) VALUES(?,?,?,?,1,'Peer',?,?)"
                db.execute(insert, (foreign, "other user", values["irc_server_name"], "#help", 5, "foreign"))
                db.execute(insert, (foreign+1, values["user_id"], values["irc_server_name"], "#help", 0, "marker"))
                db.execute("INSERT INTO Channel(userId,serverName,channel,desiredMembership,readPosition)"
                           " VALUES('other user',?,'#private-channel',0,0)", (values["irc_server_name"],))
            status, _, body = request(path="/unread", cookie=cookie)
            channels = json.loads(body)["channels"]
            check(status == 200 and {item["channel"]: item["unread"] for item in channels} == {first: "0", other: "0"}
                  and all(item["read_position"] == "0" for item in channels), "Unread counts escaped the session scope")
            status, _, body = request(path="/unread?known_through=" + first, cookie=cookie)
            entries = {item["channel"]: item for item in json.loads(body)["channels"]}
            check(status == 200 and not entries[first].get("row_html") and
                  "#help" in entries[other]["row_html"], "New channel navigation row was missing or sent repeatedly")
            check(request(path="/unread?known_through=-1", cookie=cookie)[0] == 400, "Invalid catalog boundary accepted")
            with closing(Peer(irc, "#help")) as peer:
                peer.send("first unread")
                eventually(lambda: counts(cookie)[other] == "1", "First incoming message was not unread")
                first_peer = row_id(archive, "first unread")
                for echo in (False, True):
                    irc.echo = echo
                    _, _, submission = submit(cookie, token, f"own send echo={echo}")
                    completed(cookie, submission)
                irc.send(conn, b":Collector!self@local PRIVMSG #help :unmatched own echo\r\n")
                irc.rename(conn, "NewNick")
                irc.send(conn, b":Collector!different@local PRIVMSG #help :old nickname now belongs to peer\r\n")
                irc.send(conn, b":NewNick!self@local PRIVMSG #help :own after rename\r\n")
                irc.send(conn, b":Peer!p@local TOPIC #help :topic only\r\n")
                ping(irc, conn, "NewNick", "identities")
                expected = {first: "0", other: "2"}
                check(counts(cookie) == expected and counts(cookie, "/history?channel="+other) == expected,
                      "Message direction, owner, topic, or list scope counted incorrectly")
                with closing(sqlite3.connect(archive)) as db, db:
                    # A submission association independently identifies an outgoing archive row.
                    db.execute("UPDATE Log SET incoming=1 WHERE idx IN (SELECT archiveId FROM OutgoingSubmission)")
                check(counts(cookie) == expected, "An associated outgoing message counted as incoming")

                for target in (str(foreign), str(foreign+1), str(foreign-1), row_id(archive, "own send echo=True"),
                               "0", "123x", "9223372036854775808"):
                    check(acknowledge(cookie, token, other, target)[0] == 400, ("Accepted invalid read boundary", target))
                check(acknowledge(cookie, "wrong", other, first_peer)[0] == 403, "Missing CSRF protection")
                check(request(path="/read", cookie=cookie)[0] == 405, "GET accepted for read acknowledgement")
                check(counts(cookie) == expected, "Rejected acknowledgements changed progress")
                with closing(sqlite3.connect(archive)) as db, db:
                    db.execute("CREATE TRIGGER block_read BEFORE UPDATE OF readPosition ON Channel"
                               " BEGIN SELECT RAISE(FAIL,'test read failure'); END")
                check(acknowledge(cookie, token, other, first_peer)[0] == 503, "Unstored read was accepted")
                with closing(sqlite3.connect(archive)) as db, db:
                    db.execute("DROP TRIGGER block_read")
                newer = row_id(archive, "old nickname now belongs to peer")
                for boundary, saved, unread in ((first_peer, first_peer, "1"), (newer, newer, "0"), (first_peer, newer, "0")):
                    status, _, body = acknowledge(cookie, token, other, boundary)
                    check(status == 200 and json.loads(body)["read_position"] == saved and json.loads(body)["unread"] == unread,
                          ("Nonmonotonic read or wrong remaining count", body))
                sign_out(cookie)
                for path in ("/channels", "/unread", "/history?channel="+other, "/updates?after=0&revision=0&channel="+other,
                             "/submission?id="+submission+"&channel="+first):
                    status, _, body = request(path=path, cookie=cookie)
                    check(status in (401, 303) and "data-unread-channel=" not in body and "topic only" not in body,
                          ("Revoked session opened private data", path))
                check(acknowledge(cookie, token, other, row_id(archive, "own after rename"))[0] == 401 and
                      part(cookie, token, other)[0] == 401 and join(cookie, token, "#invalid")[0] == 401 and
                      submit_to(cookie, token, other, uuid.uuid4().hex, "signed out") == 401,
                      "Revoked session performed a protected action")
                peer.send("offline help")
                irc.send(conn, b":Peer!p@local PRIVMSG #send :offline send\r\n")
                ping(irc, conn, "NewNick", "offline-counts")
        with web_server(executable, directory, irc, values):
            check(counts(login(values)) == {first: "1", other: "1"}, "Restart or sign-out lost unread state")
    finally:
        irc.close()
    print("PASS: scoped counts, own identity and outgoing associations, read validation, rollback, stale requests and restart")


def browser_case(executable, directory, certs, browser_channel):
    irc = SendingIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            other = joined_id(join(cookie, csrf(cookie), "#help"))
            state(cookie, other, "Joined")
            base = 2**53 + 1
            with closing(sqlite3.connect(archive)) as db, db:
                db.executemany("INSERT INTO Log(idx,userId,serverName,channel,logTime,nickname,logType,message)"
                               " VALUES(?,?,?,'#help',1,'Peer',5,?)",
                               ((base+3*i, values["user_id"], values["irc_server_name"], f"history {i}") for i in range(115)))
                baseline = str(base+3*114)
                db.execute("UPDATE Channel SET readPosition=? WHERE idx=?", (baseline, other))
                db.execute("UPDATE sqlite_sequence SET seq=? WHERE name='Channel'", (2**53,))
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD,
                       SUDA_CHANNEL=other, SUDA_BASELINE=baseline)
            command = ["node", Path(__file__).with_suffix(".cjs"), browser_channel]
            with closing(Peer(irc, "#help")) as peer, subprocess.Popen(command, env=env, stdin=subprocess.PIPE,
                    stdout=subprocess.PIPE, encoding="utf-8", text=True) as browser:
                try:
                    for line in browser.stdout:
                        operation, *args = json.loads(line)
                        if operation == "messages":
                            for text in args:
                                peer.send(text)
                            with closing(sqlite3.connect(archive)) as db:
                                eventually(lambda: db.execute("SELECT idx FROM Log WHERE message=?", (args[-1],)).fetchone(),
                                           "Fixture messages were not archived")
                            result = row_id(archive, args[-1])
                        elif operation == "topic":
                            irc.send(conn, b":Peer!p@local TOPIC #help :updated topic\r\n")
                            ping(irc, conn, "Collector", "topic-processed")
                            result = None
                        elif operation == "join elsewhere":
                            result = joined_id(join(cookie, csrf(cookie), "#new-channel"))
                            state(cookie, result, "Joined")
                            irc.send(conn, b":Peer!p@local PRIVMSG #new-channel :first in new channel\r\n")
                            ping(irc, conn, "Collector", "joined-elsewhere")
                        elif operation == "progress":
                            with closing(sqlite3.connect(archive)) as db:
                                result = str(db.execute("SELECT readPosition FROM Channel WHERE idx=?", (other,)).fetchone()[0])
                        else:
                            raise ValueError(operation)
                        print(json.dumps(result), file=browser.stdin, flush=True)
                    check(browser.wait(timeout=15) == 0, "Browser read scenario failed")
                finally:
                    if browser.poll() is None:
                        browser.kill()
        with web_server(executable, directory, irc, values):
            check(counts(login(values))[other] == "0", "Browser read position did not survive restart")
    finally:
        irc.close()
    print("PASS: Chrome page visibility, older and scrolled pages, in-flight acknowledgement and persisted read position")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel", help="Exercise reading in two tabs of the named Chromium channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-unread-") as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        directory = root / "protocol"
        directory.mkdir()
        protocol_case(args.executable.resolve(), directory, root)
        if args.browser_channel:
            directory = root / "browser"
            directory.mkdir()
            browser_case(args.executable.resolve(), directory, root, args.browser_channel)
