"""Verify WSS read ownership, monotonic results, revocation and the published independent worked example."""

import argparse
import copy
from contextlib import closing
import json
from pathlib import Path
import sqlite3
import ssl
import subprocess
import sys
import tempfile

from fixture_sql import connect_archive
from account_wss import account_open
from multiple_servers import Network, add_profile, join_dev
from server_connections import checked_control
from stage1_integration import check
from stage1_send import Peer, SendingIrc, csrf
from stage2_integration import ping
from stage3_auth import certificate, login, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD
from wss_client import Account, Client, UpgradeRejected

BASE = "https://127.0.0.1:44444"
CONTEXT = ssl._create_unverified_context()


def read_case(executable, directory, certs):
    with closing(Network()) as a, closing(Network()) as b:
        values = prepare(executable, directory, a, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, a, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            first_server = values["irc_server_name"]
            first = join_dev(cookie, token, first_server, "")
            second_server = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, second_server, "connect")
            b.wait_registered("OtherNick")
            second = join_dev(cookie, token, second_server, "")
            for index in range(3):
                a.send(conn, f":Peer!p@local PRIVMSG #dev :Collector read A {index}\r\n".encode())
                b.send(b.connections[0], f":Peer!p@local PRIVMSG #dev :OtherNick read B {index}\r\n".encode())
            ping(a, conn, "Collector", "read-a-ready")
            ping(b, b.connections[0], "OtherNick", "read-b-ready")
            with closing(connect_archive(archive)) as db:
                ids_a = [row[0] for row in db.execute("SELECT idx FROM Log WHERE conversationId IN (SELECT idx FROM Conversation WHERE serverName=? AND kind='channel' AND target='#dev') ORDER BY idx", (first_server,))]
                ids_b = [row[0] for row in db.execute("SELECT idx FROM Log WHERE conversationId IN (SELECT idx FROM Conversation WHERE serverName=? AND kind='channel' AND target='#dev') ORDER BY idx", (second_server,))]
            client = Client(BASE, cookie, CONTEXT)
            try:
                before = account_open(client)
                applied = Account("account")
                applied.apply(copy.deepcopy(before))
                early = client.acknowledge_read(first_server, first, str(ids_a[0]))["data"]
                later = client.acknowledge_read(first_server, first, str(ids_a[-1]))["data"]
                check(later["read_position"] == str(ids_a[-1]) and later["unread"] == "0", later)
                check(applied.acknowledge(later, applied.epoch), "Current read result rejected")
                check(not applied.acknowledge(early, applied.epoch), "Delayed earlier read result accepted")
                delayed = client.acknowledge_read(first_server, first, str(ids_a[0]))["data"]
                check(delayed["read_position"] == later["read_position"] and delayed["unread"] == "0", delayed)
                check(delayed["unread_revision"] == later["unread_revision"], "Repeated read mutated revision")
                current = account_open(client, "current")
                unread = {row['conversation']: row for row in current["state"]["unread"]['conversations']}
                check(unread[first]["count"] == "0" and unread[second]["count"] == "3", unread)
                check(len(current["state"]["mentions"]["entries"]) == 3 and
                      all(row['conversation'] == second for row in current["state"]["mentions"]["entries"]), current)
                for params, code in ((dict(server=second_server, conversation=first, displayed=str(ids_a[0])), "conversation_not_found"),
                                     (dict(server=first_server, conversation=first, displayed=str(ids_b[-1])), "invalid_read_position"),
                                     (dict(server=first_server, conversation=first, displayed="0"), "invalid_request"),
                                     (dict(server=first_server, conversation=first, displayed=str(ids_a[-1]), unread_scope="forged"), "invalid_request")):
                    result = client.command("conversation.read", **params)
                    check(result["error"]["code"] == code, result)
                saved = ids_a[-1]
                sign_out(cookie)
                for operation in ("conversation.read", "submission.send"):
                    try:
                        params = dict(server=second_server, conversation=second, displayed=str(ids_b[-1])) if operation == "conversation.read" else \
                            dict(server=first_server, conversation=first, id="f" * 32, text="revoked send")
                        client.command(operation, **params)
                        raise AssertionError("Revoked mutation returned private data")
                    except (OSError, EOFError, ValueError):
                        pass
                try:
                    Client(BASE, cookie, CONTEXT)
                    raise AssertionError("Revoked cookie reopened WSS")
                except UpgradeRejected as rejected:
                    check(rejected.status == 401, rejected.status)
                with closing(connect_archive(archive)) as db:
                    check(db.execute('SELECT readPosition FROM Conversation WHERE idx=?', (first,)).fetchone()[0] == saved,
                          "Revocation moved saved read position")
                    check(db.execute('SELECT readPosition FROM Conversation WHERE idx=?', (second,)).fetchone()[0] == 0,
                          "Revocation cleared another channel")
                check(not a.wire_messages() and not b.wire_messages(), "Revoked send reached IRC")
            finally:
                client.dispose()
    print("PASS: WSS read monotonicity, independent counts/mentions, server/channel/message ownership and revoked send/read")


def worked_example(executable, directory, certs):
    with closing(SendingIrc(echo=True)) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn, closing(Peer(irc, "#send")) as peer:
            peer.send("saved history before API example")
            ping(irc, conn, "Collector", "example-history-ready")
            command = [sys.executable, "-X", "utf8", "-B", str(Path(__file__).with_name("api_worked_example.py")), BASE,
                       "--user-id", values["user_id"], "--ca-file", str(certs / "cert.pem"), "--password-stdin",
                       "--state-directory", str(directory / "client-state"), "--resume-text", "offline API 52"]
            for run in range(2):
                with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                      text=True, encoding="utf-8") as process:
                    process.stdin.write(PASSWORD + "\n")
                    process.stdin.flush()
                    steps, entries = [], []
                    for line in process.stdout:
                        event = json.loads(line)
                        steps.append(event["step"])
                        if event["step"] == "entry":
                            entries.append(event)
                        if event["step"] == "lookup" and not run:
                            peer.send("Reply to the API example")
                        if event["step"] == "disconnected" and not run:
                            for index in range(53):
                                peer.send("offline API " + str(index))
                            ping(irc, conn, "Collector", "offline-example-ready")
                    error = process.stderr.read()
                    check(process.wait(timeout=10) == 0, error)
                    check(all(step in steps for step in ("discovery", "lookup", "read", "disconnected", "resumed")), steps)
                    if not run:
                        check([entry["text"] for entry in entries if entry["text"].startswith("offline API ")] ==
                              ["offline API " + str(index) for index in range(53)], "Worked example lost paged resume")
            writes = [line for nick, line in irc.wire_messages() if nick == "Collector"]
            check(writes == ["PRIVMSG #send :Hello from the API example"], "Repeated worked example retransmitted saved attempt")
            with closing(connect_archive(archive)) as db:
                latest = db.execute("SELECT max(idx) FROM Log").fetchone()[0]
                read = db.execute("SELECT readPosition FROM Conversation WHERE kind='channel' AND target='#send'").fetchone()[0]
                check(latest == read, "Worked example did not acknowledge its displayed live end")
    print("PASS: published example over verified TLS, discovery/history/live reply/send lookup/read, 53-entry resume and saved-attempt rerun")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-read-wss-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, run in (("read", read_case), ("example", worked_example)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)


if __name__ == "__main__":
    main()
