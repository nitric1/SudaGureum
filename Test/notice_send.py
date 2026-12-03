"""Verify typed NOTICE writes, archive outcomes, and explicit browser submissions."""
import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import subprocess
import tempfile

from channel_part import state
from conversation_wss import opened
from fixture_sql import connect_archive
from keyed_join import check_logs
from multiple_servers import Network, join_dev
from notice_receive import archive_rows, MIXED, open_client, selected, stored_key_case, wire
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually
from stage3_auth import login, web_server
from stage3_history import prepare


def attempt(client, ident, scope, target, text, **extra):
    client.send_request(ident, "irc.notice", params={**scope, "target": target, "text": text, **extra})
    answer = client.result(ident)
    check(answer["id"] == ident, answer)
    return answer


def outcome(answer, state, destination=None, message=None):
    expected = dict(state=state, history_saved=message is not None, destination=destination, message=message)
    check(answer["type"] == "result" and answer["data"] == expected, (answer, expected))


def rejects(answer, expected):
    check(answer["type"] == "error" and answer["error"]["code"] == expected, answer)


def run(executable, directory, browser):
    with closing(Network()) as irc:
        values = prepare(executable, directory, irc, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        server = values["irc_server_name"]
        with web_server(executable, directory, irc, values):
            pass  # Initialize the server profile before configuring startup commands.
        with closing(connect_archive(archive)) as db:
            db.execute("UPDATE ServerProfile SET startupCommands='NOTICE SecureBot :AUTH startup-credential'")
            db.commit()
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            source = selected(archive, "#send")
            room = join_dev(cookie, csrf(cookie), server, "")
            state(cookie, room, "Joined")
            scope = dict(server=server, conversation=source, generation="source")
            with open_client(cookie) as client:
                opened(client, "open", server, source, "source", **MIXED)
                for ident, target, text, code in [
                    ("empty", "Alice", "", "invalid_content"),
                    ("list", "Alice,Bob", "x", "invalid_content"),
                    ("mask", "$*.example", "x", "invalid_content"),
                    ("status", "@#dev", "x", "invalid_content"),
                    ("self", "collector", "x", "invalid_content"),
                    ("nickserv", "NICKSERV", "x", "invalid_content"),
                    ("service", "securebot", "x", "invalid_content"),
                    ("secret", "Alice", "startup-credential", "invalid_content"),
                    ("nul", "Alice", "x\0x", "invalid_content"),
                    ("cr", "Alice", "x\r", "invalid_content"),
                    ("lf", "Alice", "x\n", "invalid_content"),
                    ("ctcp", "Alice", "\x01ACTION test\x01", "invalid_content"),
                    ("long", "Alice", "x" * (513 - len("NOTICE Alice :\r\n")), "invalid_content"),
                    ("unjoined", "#absent", "x", "notice_destination_unavailable"),
                ]:
                    rejects(attempt(client, ident, scope, target, text), code)
                rejects(attempt(client, "stale", scope, "Alice", "x", generation="other"), "stale_scope")
                rejects(attempt(client, "wrong-source", scope, "Alice", "x", conversation=room), "stale_scope")
                rejects(attempt(client, "wrong-server", scope, "Alice", "x", server="other"), "stale_scope")
                rejects(attempt(client, "unexpected-field", scope, "Alice", "x", unknown="field"), "invalid_request")
                with open_client(cookie) as malformed:
                    opened(malformed, "malformed", server, source, "source", **MIXED)
                    raw = json.dumps(dict(type="request", id="bad-utf8", op="irc.notice",
                                          params=dict(scope, target="Alice", text="invalid-utf8-byte"))).encode()
                    malformed.frame(1, raw.replace(b"invalid-utf8-byte", b"\xff"))
                    while True:
                        opcode, _, payload = malformed.receive_frame()
                        if opcode == 8:
                            check(payload[:2] == b"\x03\xef", payload)  # Invalid WebSocket UTF-8 (1007).
                            malformed.frame(8, payload)
                            malformed.closed = True
                            break
                check(not archive_rows(archive) and sum(line.startswith("NOTICE ") for _, line in irc.frames) == 1,
                      "Rejected request reached IRC or created history")

                note = "shared body <tag>"
                for ident in ("one", "two"):
                    answer = attempt(client, ident, scope, "#dev", note)
                    saved = archive_rows(archive)[-1]
                    outcome(answer, "written", room, str(saved[0]))
                    check(saved[2:] == ("#dev", "Collector", 4, note, 0, 0), saved)
                eventually(lambda: sum(line == "NOTICE #dev :" + note for _, line in irc.frames) == 2,
                           "Two explicit identical sends did not produce exactly two writes")
                wire(irc, conn, [
                    b":Collector!test@localhost NOTICE #dev :shared body <tag>",
                    b":Collector!test@localhost NOTICE #dev :shared body <tag>",
                    b":Alice!other@user NOTICE #dev :shared body <tag>",
                    b":Alice!other@user PRIVMSG #dev :shared body <tag>",
                    b":Alice!other@user PRIVMSG #dev :\x01ACTION shared body <tag>\x01",
                ], barrier="same-body")
                check([(row[4], row[6]) for row in archive_rows(archive)] ==
                      [(4, 0), (4, 0), (4, 1), (5, 1), (5, 1)], archive_rows(archive))
                boundary = "é" * ((512 - len("NOTICE Alice :\r\n")) // 2)
                boundary += "x" * (512 - len(("NOTICE Alice :" + boundary + "\r\n").encode()))
                answer = attempt(client, "at-limit", scope, "Alice", boundary)
                irc.wait("Collector", "NOTICE Alice :" + boundary)
                peer = selected(archive, "Alice")
                outcome(answer, "written", peer, str(archive_rows(archive)[-1][0]))
                wire(irc, conn, [b":local 401 Collector Alice :delayed notice error"], barrier="notice-error")

                with closing(connect_archive(archive)) as db:
                    db.execute("CREATE TRIGGER TestNoticeArchiveFailure BEFORE INSERT ON Log "
                               "WHEN NEW.logType=4 AND NEW.message='reject archive' "
                               "BEGIN SELECT RAISE(ABORT, 'fixture'); END")
                    db.commit()
                    try:
                        answer = attempt(client, "archive-failure", scope, "NoSavedPeer", "reject archive")
                        outcome(answer, "written")
                        irc.wait("Collector", "NOTICE NoSavedPeer :reject archive")
                        check(not db.execute("SELECT 1 FROM Conversation WHERE target='NoSavedPeer'").fetchone(),
                              "Failed first notice left a peer behind")
                    finally:
                        db.execute("DROP TRIGGER TestNoticeArchiveFailure")
                        db.commit()
                client.send_request("lost", "irc.notice", params=dict(scope, target="#dev", text="lost-reply"))
                irc.wait("Collector", "NOTICE #dev :lost-reply")
                # Intentionally discard all in-flight responses and then open a fresh selection.
                client.dispose()
                client.closed = True
            with open_client(cookie) as reconnected:
                eventually(lambda: any(row[5] == "lost-reply" for row in archive_rows(archive)),
                           "The write whose reply was dropped was not archived")
                fresh = opened(reconnected, "fresh", server, room, "fresh", **MIXED)
                check(sum(e["text"] == "lost-reply" for e in fresh["entries"]) == 1, fresh)
                check(not any(e.get("submission") for e in fresh["entries"] if e["kind"] == "notice"), fresh)
            if browser:
                with closing(connect_archive(archive)) as db:
                    db.execute("CREATE TRIGGER TestNoticeArchiveFailure BEFORE INSERT ON Log "
                               "WHEN NEW.logType=4 AND NEW.message='browser archive failure' "
                               "BEGIN SELECT RAISE(ABORT,'fixture'); END")
                    db.commit()
                    try:
                        subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser, source],
                                       env=dict(os.environ, SUDA_TEST_SESSION=cookie), check=True, timeout=70)
                    finally:
                        db.execute("DROP TRIGGER TestNoticeArchiveFailure")
                        db.commit()
            with closing(connect_archive(archive)) as db:
                for table in ("OutgoingSubmission", "OutgoingEcho"):
                    check(not db.execute(f"SELECT 1 FROM {table}").fetchone(), "NOTICE used durable chat-attempt tables")
            check(sum(line == "NOTICE #dev :lost-reply" for _, line in irc.frames) == 1, "The lost request replayed")
    check_logs(directory, ["startup-credential", "reject archive", boundary])
    print("PASS: scoped notice writes, exact results, destination archive, validation, failure atomicity and no replay")


def check_saved_key_send(cookie, server, source, key):
    scope = dict(server=server, conversation=source, generation="source")
    with open_client(cookie) as client:
        opened(client, "open", server, source, "source", **MIXED)
        rejects(attempt(client, "saved-key-text", scope, "UncreatedPeer", "contains " + key), "invalid_content")
        rejects(attempt(client, "saved-key-target", scope, key, "destination"), "invalid_content")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="notice-send-") as temp:
        directory = Path(temp)
        certificate(directory, args.openssl)
        run(args.executable.resolve(), directory, args.browser_channel)
        restore = directory / "restore"
        restore.mkdir()
        certificate(restore, args.openssl)
        stored_key_case(args.executable.resolve(), restore, check_saved_key_send)
