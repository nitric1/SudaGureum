"""Exercise channel collection against a real Archive.db using loopback IRC."""

import argparse
import contextlib
import json
from pathlib import Path
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True

from fixture_sql import connect_archive
from stage1_integration import (LocalIrc, check, config_text, launch, signal_child,
                                write_config)


class MappingIrc(LocalIrc):
    def __init__(self, mapping=None):
        self.mapping = mapping
        self.relayed = []
        super().__init__()

    def send(self, conn, data):
        super().send(conn, data)
        if b" PRIVMSG " in data:
            with self.changed:
                self.relayed.append(data.decode().rstrip("\r\n"))
                self.changed.notify_all()
        if self.mapping and data.startswith(b":local 001 "):
            nickname = data.split()[2].decode()
            super().send(conn, f":local 005 {nickname} CASEMAPPING={self.mapping} :supported\r\n".encode())


def eventually(predicate, message, timeout=8):
    deadline = time.monotonic() + timeout
    while not predicate():
        check(time.monotonic() < deadline, message)
        time.sleep(0.03)


def rows(path):
    if not path.exists():
        return []
    with contextlib.closing(connect_archive(path, timeout=0.2)) as db:
        try:
            return db.execute('SELECT l.idx,c.userId,c.serverName,c.target,l.logTime,l.nickname,l.logType,l.message FROM Log l JOIN Conversation c ON c.idx=l.conversationId ORDER BY l.idx').fetchall()
        except sqlite3.OperationalError as error:
            if "no such table" in str(error):
                return []  # The first INSERT may still be creating the schema.
            raise


@contextlib.contextmanager
def running(executable, directory, irc, values):
    with irc.changed:
        irc.frames.clear()
    connection_index = len(irc.connections)
    config = directory / "test.conf"
    write_config(config, values)
    process = launch(executable, config, directory)
    try:
        irc.wait(values["irc_nickname"], f"JOIN :{values['irc_channel']}")
        yield irc.connections[connection_index]
    finally:
        if process.poll() is None:
            signal_child(process.pid)
        try:
            output = process.communicate(timeout=8)[0].decode(errors="replace")
        except subprocess.TimeoutExpired:
            process.kill()
            output = process.communicate()[0].decode(errors="replace")
            raise AssertionError(f"Shutdown stalled: {output}")
        check(process.returncode == 0, output)
        (directory / "last-output.txt").write_text(output, encoding="utf-8")


def ping(irc, conn, nickname, token):
    irc.send(conn, f"PING :{token}\r\n".encode())
    irc.wait(nickname, f"PONG :{token}")


@contextlib.contextmanager
def sender(irc, nickname):
    with socket.create_connection(("127.0.0.1", irc.port), timeout=3) as conn:
        conn.sendall(f"USER test 0 * :test\r\nNICK {nickname}\r\n".encode())

        def send(target, message):
            command = f"PRIVMSG {target} :{message}"
            conn.sendall(f"{command}\r\n".encode())
            irc.wait(nickname, command)
            eventually(lambda: any(line.endswith(" " + command) for line in irc.relayed),
                       f"Server did not relay {command}")

        yield send


def settings(directory, irc, channel="#Stage[One]\\^"):
    values = config_text(directory, irc.port, False, "Collector", channel)
    # SQLite requires UTF-8 paths even on Windows. Logs remain in an ASCII path.
    values["data_path"] = str(directory / "\uc790\ub8cc" / "Data")
    return values


def assert_messages(records, values, expected, earliest, latest):
    check(len(records) == len(expected), f"Unexpected archive count: {records}")
    check([record[0] for record in records] == sorted({record[0] for record in records}),
          f"Duplicate or unordered record IDs: {records}")
    for record, (nickname, message) in zip(records, expected):
        check(record[1:4] == (values["user_id"], values["irc_server_name"], values["irc_channel"]),
              f"Wrong archive key: {record}")
        check(earliest <= record[4] <= latest, f"Not a receipt timestamp: {record}")
        check(record[5:] == (nickname, 5, message), f"Wrong sender/type/body: {record}")


def collection_case(executable, directory):
    irc = MappingIrc()
    values = settings(directory, irc)
    archive = Path(values["data_path"]) / "Archive.db"
    earliest = int(time.time())
    try:
        with running(executable, directory, irc, values) as conn:
            with sender(irc, "Alice") as send:
                send(values["irc_channel"], "A: hello <IRC> & 'quotes'")
            with sender(irc, "\ubcf4\ub0b8\uc774") as send:
                send("#sTAGE{oNE}|~", "B: \uc548\ub155 \u2601")
                send("#unconfigured", "must not archive another channel")
                send(values["irc_nickname"], "must not archive a private message")
                send(values["irc_nickname"].lower(), "must not archive a differently cased private target")
            eventually(lambda: len(rows(archive)) == 2, "A and B were not archived")
            ping(irc, conn, values["irc_nickname"], "after-collection")
        records = rows(archive)
        assert_messages(records, values,
                        [("Alice", "A: hello <IRC> & 'quotes'"), ("\ubcf4\ub0b8\uc774", "B: \uc548\ub155 \u2601")],
                        earliest, int(time.time()))
    finally:
        irc.close()
    print("PASS: configured channel, RFC1459 casing, receipt time/sender/body/order/count, private exclusion, UTF-8 data path")


def mapping_case(executable, directory, mapping, accepted, rejected):
    irc = MappingIrc(mapping)
    values = settings(directory, irc)
    archive = Path(values["data_path"]) / "Archive.db"
    earliest = int(time.time())
    try:
        with running(executable, directory, irc, values) as conn:
            with sender(irc, "MappingSender") as send:
                send(accepted, "accepted")
                send(rejected, "rejected")
            eventually(lambda: len(rows(archive)) >= 1, f"No archive for {mapping}")
            ping(irc, conn, values["irc_nickname"], "mapping-finished")
        assert_messages(rows(archive), values, [("MappingSender", "accepted")], earliest, int(time.time()))
    finally:
        irc.close()
    print(f"PASS: CASEMAPPING={mapping}")


def mapping_update_case(executable, directory):
    irc = MappingIrc("ascii")
    values = settings(directory, irc)
    archive = Path(values["data_path"]) / "Archive.db"
    earliest = int(time.time())
    try:
        with running(executable, directory, irc, values) as conn:
            with sender(irc, "MappingSender") as send:
                send(values["irc_channel"], "initial")
                irc.send(conn, b":local 005 Collector CASEMAPPING=rfc1459 :supported\r\n")
                send("#stage{one}|~", "updated")
                irc.send(conn, b":local 005 Collector CASEMAPPING=ascii SAFELIST :supported\r\n")
                send("#stage{one}|~", "rejected after update")
                send(values["irc_channel"], "ascii again")
                irc.send(conn, b":local 005 Collector -CASEMAPPING :supported\r\n")
                send("#stage{one}|~", "default after removal")
            ping(irc, conn, values["irc_nickname"], "mapping-updates-finished")
        assert_messages(rows(archive), values,
                        [("MappingSender", text) for text in
                         ("initial", "updated", "ascii again", "default after removal")],
                        earliest, int(time.time()))
    finally:
        irc.close()
    print("PASS: CASEMAPPING replacement/removal and valueless ISUPPORT tokens")


def failure_case(executable, directory):
    irc = MappingIrc()
    values = settings(directory, irc, "#failures")
    archive = Path(values["data_path"]) / "Archive.db"
    blocked = Path(values["data_path"])
    blocked.parent.mkdir(parents=True)
    blocked.write_text("not a directory", encoding="ascii")
    try:
        config = directory / "test.conf"
        write_config(config, values)
        refused = subprocess.run([executable, "--config", config], cwd=directory, capture_output=True, timeout=8)
        check(refused.returncode != 0 and not irc.connections, "Server started with an unusable data directory")
        blocked.unlink()
        with running(executable, directory, irc, values) as conn:
            with sender(irc, "FailureSender") as send:
                send(values["irc_channel"], "before-failures")
                eventually(lambda: len(rows(archive)) >= 1, "Fresh startup did not resume collection")
                for action in ("FAIL, 'injected storage failure'", "IGNORE"):
                    with contextlib.closing(connect_archive(archive)) as db:
                        db.execute(f"CREATE TRIGGER block_insert BEFORE INSERT ON Log BEGIN SELECT RAISE({action}); END")
                        db.commit()
                    token = "exception" if action.startswith("FAIL") else "no-row"
                    send(values["irc_channel"], token)
                    # sender() waits for relay completion, so PING is an ordered receive barrier.
                    ping(irc, conn, values["irc_nickname"], f"after-{token}")
                    with contextlib.closing(connect_archive(archive)) as db:
                        db.execute("DROP TRIGGER block_insert")
                        db.commit()
                send(values["irc_channel"], "after-failures")
                eventually(lambda: len(rows(archive)) >= 2, "Collection stopped after a storage failure")
                ping(irc, conn, values["irc_nickname"], "after-recovery")
        check([row[-1] for row in rows(archive)] == ["before-failures", "after-failures"], rows(archive))
        with contextlib.closing(connect_archive(archive)) as db:
            check(db.execute("SELECT state FROM CollectionState").fetchone() == (2,),
                  "Collection state did not recover before the final shutdown")
        output = (directory / "last-output.txt").read_text(encoding="utf-8")
        check(output.count("Archive write failed for user 'test owner' server 'test network' channel '#failures'") == 2, output)
        check("injected storage failure" in output and "Message insertion failed" in output, output)
    finally:
        irc.close()
    print("PASS: unusable data directory blocks startup; collection recovers from runtime insert failures")


def saved_channel_id(values):
    with contextlib.closing(connect_archive(Path(values["data_path"]) / "Archive.db")) as db:
        row = db.execute(
            "SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='channel' AND target=?",
            (values["user_id"], values["irc_server_name"], values["irc_channel"]),
        ).fetchone()
    check(row is not None, "Saved fixture channel is missing")
    return str(row[0])


def read_archive(reader, values, conversation=None, missing=False):
    # The test-only reader uses Archive's default Data directory, with the same actual file.
    result = subprocess.run([str(reader), values["user_id"], values["irc_server_name"], conversation or saved_channel_id(values)],
                            cwd=Path(values["data_path"]).parent, capture_output=True, timeout=8)
    if missing:
        check(result.returncode != 0, "Foreign or missing conversation unexpectedly resolved")
        return []
    check(result.returncode == 0, result.stderr.decode(errors="replace"))
    result = json.loads(result.stdout.decode("utf-8"))
    check(result["range"] == result["recent"], f"Archive read paths disagree: {result}")
    return result["range"]


def restart_case(executable, directory, reader):
    irc = MappingIrc()
    values = settings(directory, irc, "#Restart[History]")
    archive = Path(values["data_path"]) / "Archive.db"
    expected = [("Alice", "A: before restart"), ("\ubcf4\ub0b8\uc774", "B: \uc7ac\uc2dc\uc791 \uc804")]
    earliest = int(time.time())
    try:
        with running(executable, directory, irc, values) as conn:
            with sender(irc, expected[0][0]) as send:
                send(values["irc_channel"], expected[0][1])
            with sender(irc, expected[1][0]) as send:
                send("#restart{history}", expected[1][1])
                send(values["irc_nickname"], "private before restart")
            ping(irc, conn, values["irc_nickname"], "before-restart")
            before = rows(archive)
            assert_messages(before, values, expected, earliest, int(time.time()))
            snapshot = read_archive(reader, values)
            check(snapshot == [list(row[4:]) for row in before], "Archive::read differs from stored A/B")
        original_config = (directory / "test.conf").read_bytes()
        check(read_archive(reader, values) == snapshot, "A/B changed when reopening after shutdown")

        with running(executable, directory, irc, values) as conn:
            check((directory / "test.conf").read_bytes() == original_config, "Restart configuration changed")
            check(rows(archive) == before, "Restart changed the original records or archive IDs")
            check(read_archive(reader, values) == snapshot, "A/B were not retained after restart")
            with sender(irc, "Carol") as send:
                send(values["irc_channel"], "C: after restart")
                send(values["irc_nickname"], "private after restart")
                send("#another-channel", "another channel after restart")
            ping(irc, conn, values["irc_nickname"], "after-restart")
            after = rows(archive)
            assert_messages(after, values, expected + [("Carol", "C: after restart")], earliest, int(time.time()))
            check(after[:2] == before and after[2][0] > before[-1][0], "C did not follow unchanged A/B")
            check(read_archive(reader, values) == [list(row[4:]) for row in after], "Archive::read lost A/B/C")
        check(read_archive(reader, values) == [list(row[4:]) for row in after], "Final reopen lost A/B/C")
        conversation = saved_channel_id(values)
        for key in ("user_id", "irc_server_name"):
            check(read_archive(reader, dict(values, **{key: "not the configured history"}),
                               conversation, missing=True) == [], f"Archive::read did not isolate {key}")
        read_archive(reader, values, str(2**63 - 1), missing=True)
    finally:
        irc.close()
    print("PASS: same Archive.db after restart retains A/B metadata and IDs, appends C once, and reads through both Archive paths")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--archive-reader", type=Path, required=True,
                        help="Test/ArchiveRead.vcxproj executable for both existing Archive::read paths")
    args = parser.parse_args()
    executable = args.executable.resolve()
    reader = args.archive_reader.resolve()
    check(reader.is_file(), f"Build the archive reader first: {reader}")
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-stage2-") as temp:
        root = Path(temp)
        subprocess.run([args.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", str(root / "key.pem"), "-out", str(root / "cert.pem"),
                        "-days", "1", "-subj", "/CN=localhost"], check=True, capture_output=True)
        cases = [("collection", collection_case), ("failures", failure_case),
                 ("mapping-updates", mapping_update_case)]
        for repeat in range(2):
            cases.append((f"restart-{repeat}", lambda exe, directory: restart_case(exe, directory, reader)))
        for mapping, accepted, rejected in (
                ("ascii", "#sTAGE[oNE]\\^", "#Stage{One}|~"),
                ("rfc1459", "#sTAGE{oNE}|~", "#another"),
                ("rfc1459-strict", "#sTAGE{oNE}|^", "#Stage{One}|~"),
                ("strict-rfc1459", "#sTAGE{oNE}|^", "#Stage{One}|~"),
                ("unknown", "#Stage[One]\\^", "#stage[one]\\^")):
            cases.append((mapping, lambda exe, directory, m=mapping, a=accepted, r=rejected:
                          mapping_case(exe, directory, m, a, r)))
        for name, run in cases:
            directory = root / name
            directory.mkdir()
            for filename in ("cert.pem", "key.pem"):
                (directory / filename).write_bytes((root / filename).read_bytes())
            run(executable, directory)


if __name__ == "__main__":
    main()
