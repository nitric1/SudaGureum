"""Verify collection lifecycle and durable gap boundaries with controllable local IRC."""

import argparse
from contextlib import closing, contextmanager, suppress
import json
from pathlib import Path
import socket
import sqlite3
import ssl
import subprocess
import tempfile
import threading
import time

from fixture_sql import connect_archive, seed_config, seed_log
from archive_schema import current_archive_schema
from stage1_integration import check, launch, signal_child, write_config
from stage2_integration import MappingIrc, eventually, ping, rows, saved_channel_id, settings
from stage3_auth import certificate, web_server
from stage3_setup import PASSWORD, setup


class RecoveryIrc(MappingIrc):
    """The collector's JOIN confirmation, transport and listener can be controlled separately."""

    def __init__(self, hold_joins=False, nickname="Collector", reject_registrations=0, tls_context=None):
        self.hold_joins = hold_joins
        self.nickname = nickname
        self.pending_joins = []
        self.reject_registrations = reject_registrations
        super().__init__()
        self.context = tls_context

    def accept(self):
        listener = self.listener
        while True:
            try:
                conn, _ = listener.accept()
                if self.context:
                    try:
                        conn = self.context.wrap_socket(conn, server_side=True)
                    except (ssl.SSLError, ConnectionError):
                        conn.close()
                        continue
                self.connections.append(conn)
                threading.Thread(target=self.read, args=(conn,), daemon=True).start()
            except OSError:
                return

    def send(self, conn, data):
        if self.reject_registrations and data.startswith(b":local 001 "):
            self.reject_registrations -= 1
            super().send(conn, f":local 433 * {self.nickname} :Nickname temporarily in use\r\n".encode())
            return
        if self.hold_joins and data.startswith(f":{self.nickname}!".encode()) and b" JOIN " in data:
            with self.changed:
                self.pending_joins.append((conn, data))
                self.changed.notify_all()
            return
        super().send(conn, data)

    def release_joins(self):
        self.hold_joins = False
        with self.changed:
            pending, self.pending_joins = self.pending_joins, []
        for conn, data in pending:
            with suppress(OSError):
                super().send(conn, data)

    def drop(self, conn):
        with suppress(OSError):
            conn.shutdown(socket.SHUT_RDWR)

    def pause(self):
        with suppress(OSError):
            self.listener.shutdown(socket.SHUT_RDWR)
        self.listener.close()
        for conn in self.connections:
            self.drop(conn)

    def resume(self):
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", self.port))
        self.listener.listen()
        threading.Thread(target=self.accept, daemon=True).start()

    def close(self):
        self.pause()
        for conn in self.connections:
            with suppress(OSError):
                conn.close()


def prepare(executable, directory, irc, certificates, channel="#collection"):
    values = settings(directory, irc, channel)
    values.update(ssl_certificate_file=str(certificates / "cert.pem"),
                  ssl_private_key_file=str(certificates / "key.pem"))
    write_config(directory / "test.conf", values)
    check(setup(executable, directory, PASSWORD + "\n" + PASSWORD + "\n").returncode == 0, "Setup failed")
    return values


def snapshot(values):
    with closing(connect_archive(Path(values["data_path"]) / "Archive.db")) as db:
        key = (values["user_id"], values["irc_server_name"], values["irc_channel"])
        state = db.execute("SELECT state FROM CollectionState WHERE conversationId=(SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='channel' AND target=?)", key).fetchone()
        gaps = db.execute("SELECT idx,afterMessageId,stoppedAt,resumedAt,uncertainStart FROM CollectionGap WHERE conversationId=(SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='channel' AND target=?) ORDER BY idx", key).fetchall()
    return (state[0] if state else 0), gaps


def wait_state(values, state, gap_count):
    eventually(lambda: snapshot(values)[0] == state and len(snapshot(values)[1]) == gap_count,
               f"Expected state {state}, {gap_count} gap(s); got {snapshot(values)}")
    return snapshot(values)[1]


def receive(irc, conn, values, message):
    irc.send(conn, f":Sender!test@localhost PRIVMSG {values['irc_channel']} :{message}\r\n".encode())
    ping(irc, conn, values["irc_nickname"], "received-" + message)


@contextmanager
def application(executable, directory, values, clean_exit=True):
    """Drain output continuously; callers can inspect/kill a process before any IRC JOIN."""
    write_config(directory / "test.conf", values)
    process = launch(executable, directory / "test.conf", directory)
    chunks = []
    process.fixture_output = chunks
    reader = threading.Thread(target=lambda: chunks.extend(iter(process.stdout.readline, b"")), daemon=True)
    reader.start()
    try:
        yield process
    finally:
        if process.poll() is None:
            signal_child(process.pid)
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            raise AssertionError("Shutdown stalled")
        reader.join(timeout=3)
        process.stdout.close()
        output = b"".join(chunks).decode(errors="replace")
        (directory / "last-output.txt").write_text(output, encoding="utf-8")
        if clean_exit:
            check(process.returncode == 0, output)


def lifecycle_case(executable, reader, directory, certificates):
    irc = RecoveryIrc(hold_joins=True)
    values = prepare(executable, directory, irc, certificates)
    archive = Path(values["data_path"]) / "Archive.db"
    # Keep a preexisting 64-bit message ID as the collection boundary.
    with closing(connect_archive(archive)) as db:
        db.executescript(current_archive_schema())
        seed_config(db, values)
        seed_log(db, 2 ** 31 + 7, values['user_id'], values['irc_server_name'], values['irc_channel'], int(time.time()) - 60, 'Earlier', 5, 'legacy message', 1, 0)
        db.commit()
    legacy = rows(archive)
    try:
        with web_server(executable, directory, irc, values) as conn:
            wait_state(values, 0, 0)
            irc.send(conn, f":Other!test@localhost JOIN :{values['irc_channel']}\r\n"
                     f":Collector!test@localhost JOIN :#elsewhere\r\n".encode())
            receive(irc, conn, values, "before-own-join")
            check(snapshot(values) == (0, []) and rows(archive) == legacy, "Registration/another JOIN started collection")
            irc.release_joins()
            wait_state(values, 1, 0)
            receive(irc, conn, values, "A")
            receive(irc, conn, values, "B")
            before = rows(archive)
            check(len(before) == 3 and before[:1] == legacy, before)
            irc.send(conn, f":Collector!test@localhost JOIN :{values['irc_channel']}\r\n".encode())
            ping(irc, conn, values["irc_nickname"], "duplicate-own-join")
            check(snapshot(values) == (1, []), "Repeated own JOIN created an interruption")
            stopped = int(time.time())
            # ERROR and the cancelled read/write callbacks must converge on one interval.
            irc.send(conn, ("ERROR :first\r\nERROR :repeated\r\nPING :after-error\r\n"
                            f":Collector!test@localhost JOIN :{values['irc_channel']}\r\n"
                            f":Sender!test@localhost PRIVMSG {values['irc_channel']} :after-error\r\n").encode())
            gap = wait_state(values, 2, 1)[0]
            check(gap[1] == before[-1][0] and stopped <= gap[2] <= int(time.time()) and gap[3:] == (None, 0), gap)
            check(rows(archive) == before, "Messages after ERROR changed the stopped collection")
        check(snapshot(values) == (2, [gap]), "Shutdown changed an existing open interruption")
        irc.hold_joins = True
        with web_server(executable, directory, irc, values) as conn:
            check(snapshot(values) == (2, [gap]), "Restart lost the open interval or its start")
            irc.release_joins()
            closed = wait_state(values, 1, 1)[0]
            check(closed[:3] == gap[:3] and closed[3] is not None and closed[4] == 0, closed)
            receive(irc, conn, values, "D")
            after = rows(archive)
            check(after[:3] == before and len(after) == 4 and after[-1][7] == "D", after)
        state, gaps = snapshot(values)
        check(state == 2 and len(gaps) == 2 and gaps[1][1] == after[-1][0] and gaps[1][3] is None,
              "Clean shutdown did not retain the off-time boundary")
        result = subprocess.run([str(reader), values["user_id"], values["irc_server_name"], saved_channel_id(values)],
                                cwd=archive.parent.parent, capture_output=True, timeout=8)
        check(result.returncode == 0, result.stderr.decode(errors="replace"))
        parsed = json.loads(result.stdout.decode())
        check(parsed["collectionState"] == state and parsed["gaps"] == [list(g) for g in gaps], parsed)
        check(parsed["rangeIds"] == [row[0] for row in after], "Reader changed the existing message IDs")
    finally:
        irc.close()
    print("PASS: own configured JOIN, waiting/interrupted states, duplicate errors, durable ID anchors, restart and clean off-time")


def crash_case(executable, directory, certificates):
    irc = RecoveryIrc()
    values = prepare(executable, directory, irc, certificates)
    try:
        with application(executable, directory, values, clean_exit=False) as process:
            irc.wait("Collector", f"JOIN :{values['irc_channel']}")
            conn = irc.connections[-1]
            receive(irc, conn, values, "last-confirmed")
            wait_state(values, 1, 0)
            process.kill()
            process.wait(timeout=5)
        before = rows(Path(values["data_path"]) / "Archive.db")
        irc.hold_joins = True
        with web_server(executable, directory, irc, values) as conn:
            gap = wait_state(values, 2, 1)[0]
            check(gap[1] == before[-1][0] and gap[2] == before[-1][4] and gap[3:] == (None, 1), gap)
            ping(irc, conn, values["irc_nickname"], "restart-before-own-join")
        with web_server(executable, directory, irc, values):
            check(snapshot(values) == (2, [gap]), "Another restart duplicated an uncertain interval")
            irc.release_joins()
            closed = wait_state(values, 1, 1)[0]
            check(closed[:3] == gap[:3] and closed[3] is not None and closed[4] == 1, closed)
    finally:
        irc.close()
    print("PASS: unclean process exit keeps last confirmed activity distinct from an unknown interruption time")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--archive-reader", type=Path, required=True)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-stage5-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, run in (("lifecycle", lambda d: lifecycle_case(args.executable.resolve(), args.archive_reader.resolve(), d, root)),
                          ("crash", lambda d: crash_case(args.executable.resolve(), d, root))):
            directory = root / name
            directory.mkdir()
            run(directory)


if __name__ == "__main__":
    main()
