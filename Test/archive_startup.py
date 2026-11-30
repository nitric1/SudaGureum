"""Exercise account and archive compatibility through server startup, setup, and sign-in."""

import argparse
from contextlib import closing
from pathlib import Path
import shutil
import socket
import sqlite3
import subprocess
import tempfile

from archive_schema import (archive_0_2_schema, archive_0_3_schema, archive_before_mentions,
                            archive_before_nickserv, archive_before_server_password, archive_before_startup_commands,
                            current_archive_schema)
from stage1_integration import certificate, check
from stage2_integration import MappingIrc
from stage3_auth import login, web_server
from stage3_history import history, prepare


def check_rejection(executable, directory, rejected, irc, expected, *, setup=False):
    def database_contents():
        return {path.name: path.read_bytes() for name in ("User.db", "Archive.db")
                for suffix in ("", "-wal", "-shm", "-journal")
                if (path := rejected.with_name(name + suffix)).exists()}

    original = database_contents()
    connections = len(irc.connections)
    # An early HTTPS bind would fail on the reserved port before the schema diagnostic.
    family = socket.AF_INET6 if socket.has_ipv6 else socket.AF_INET
    with socket.socket(family) as reserved:
        if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
            reserved.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        reserved.bind(("::1" if family == socket.AF_INET6 else "127.0.0.1", 44444))
        reserved.listen()
        command = [executable, "--config", directory / "test.conf"]
        if setup:
            command.append("--setup-account")
        result = subprocess.run(command, cwd=directory, input=b"", capture_output=True, timeout=10)
    diagnostic = (result.stderr + result.stdout).decode(errors="replace")
    check(result.returncode != 0 and str(rejected) in diagnostic, diagnostic)
    for text in expected:
        check(text.casefold() in diagnostic.casefold(), diagnostic)
    check(database_contents() == original, "Startup created or modified a database on rejection")
    check(len(irc.connections) == connections, "An IRC connection was opened on startup failure")


def check_account_rejection(executable, directory, archive, irc):
    account = archive.with_name("User.db")
    compatible_account = account.read_bytes()
    with closing(sqlite3.connect(account)) as db:
        db.execute("ALTER TABLE User RENAME COLUMN passwordHash TO obsoleteHash")
    check_rejection(executable, directory, account, irc, ("passwordHash",))
    check_rejection(executable, directory, account, irc, ("passwordHash",), setup=True)
    saved_archive = directory / "saved-archive.db"
    archive.rename(saved_archive)
    check_rejection(executable, directory, account, irc, ("passwordHash",))

    for sql, expected in (("DROP TABLE UserServer", "UserServer"),
                          ("ALTER TABLE User ADD COLUMN optionalNote TEXT", "User"),
                          ("CREATE TABLE Extra(value TEXT)", "Extra"),
                          ("CREATE TRIGGER User AFTER INSERT ON User BEGIN SELECT 1; END", "unexpected trigger user"),
                          ("DROP INDEX UserIndex", "UserIndex"),
                          ("DROP INDEX UserIndex; CREATE INDEX UserIndex ON User(userId DESC)", "UserIndex"),
                          ("DROP INDEX UserIndex; CREATE INDEX UserIndex ON User(passwordHash)", "UserIndex")):
        account.write_bytes(compatible_account)
        with closing(sqlite3.connect(account)) as db:
            db.executescript(sql)
        check_rejection(executable, directory, account, irc, (expected,))
        check_rejection(executable, directory, account, irc, (expected,), setup=True)
    for invalid in (b"", b"This is not a SQLite database."):
        account.write_bytes(invalid)
        check_rejection(executable, directory, account, irc, ())
        check_rejection(executable, directory, account, irc, (), setup=True)
    account.write_bytes(compatible_account)
    saved_archive.rename(archive)


def check_wal_rejection(executable, directory, values, irc):
    data = Path(values["data_path"])
    for name, table in (("User.db", "User"), ("Archive.db", "Log")):
        path = data / name
        if name == "Archive.db":
            # Checking the valid account first must not leave sidecars when the archive is rejected.
            with closing(sqlite3.connect(data / "User.db")) as db:
                db.execute("PRAGMA journal_mode=WAL")
        backup = directory / ("saved-" + name)
        shutil.copyfile(path, backup)
        change = f"ALTER TABLE {table} ADD COLUMN obsolete TEXT"
        with closing(sqlite3.connect(path)) as db:
            db.execute("PRAGMA journal_mode=WAL")
            db.execute(change)
        wal = data / (name + "-wal")
        shm = data / (name + "-shm")
        check(not wal.exists() and not shm.exists(), "Expected a checkpointed WAL database")
        check_rejection(executable, directory, path, irc, (table,))
        if name == "User.db":
            check_rejection(executable, directory, path, irc, (table,), setup=True)

        # A copied, uncheckpointed WAL can contain the only evidence of a schema change.
        shutil.copyfile(backup, path)
        with closing(sqlite3.connect(path)) as db:
            db.execute("PRAGMA journal_mode=WAL")
            db.execute(change)
            main_bytes, wal_bytes = path.read_bytes(), wal.read_bytes()
            check_rejection(executable, directory, path, irc, (table,))
        path.write_bytes(main_bytes)
        wal.write_bytes(wal_bytes)
        check(not shm.exists(), "Unexpected shared-memory index in orphan WAL fixture")
        check_rejection(executable, directory, path, irc, (table,))
        wal.unlink()
        shutil.copyfile(backup, path)

    # A valid schema may also exist only in committed WAL frames.
    path = data / "Archive.db"
    with closing(sqlite3.connect(path)) as db:
        db.execute("PRAGMA journal_mode=WAL")
        db.execute("DROP INDEX LogIndex")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        db.execute("CREATE INDEX LogIndex ON Log(userId,serverName,channel,logTime DESC)")
        main_bytes, wal_bytes = path.read_bytes(), Path(str(path) + "-wal").read_bytes()
    path.write_bytes(main_bytes)
    Path(str(path) + "-wal").write_bytes(wal_bytes)
    with web_server(executable, directory, irc, values):
        history(login(values), [])


def run(executable, directory, openssl):
    certificate(directory, openssl)
    irc = MappingIrc()
    try:
        values = prepare(executable, directory, irc, directory, "#archive")
        archive = Path(values["data_path"]) / "Archive.db"
        check(not archive.exists(), "Account setup unexpectedly created the archive")
        with web_server(executable, directory, irc, values):
            history(login(values), [])
        check_account_rejection(executable, directory, archive, irc)
        check_wal_rejection(executable, directory, values, irc)
        with closing(sqlite3.connect(archive.with_name("User.db"))) as db:
            db.executescript('DROP INDEX UserIndex; CREATE INDEX "UserIndex" ON [User] (`userId` ASC)')
        with closing(sqlite3.connect(archive)) as db:
            db.executescript('DROP INDEX LogIndex; CREATE INDEX [LogIndex] ON "Log"'
                             ' (`userId` asc, "serverName", [channel] ASC, "logTime" DESC)')
        with web_server(executable, directory, irc, values):
            history(login(values), [])
        archive.rename(directory / "fresh.db")

        old_schema = archive_0_2_schema()
        with closing(sqlite3.connect(archive)) as db:
            db.executescript(old_schema)
            db.execute("INSERT INTO Log(userId,serverName,channel,logTime,nickname,logType,message)"
                       " VALUES(?,?,?,1,'Peer',5,'From 0.2')",
                       (values["user_id"], values["irc_server_name"], values["irc_channel"]))
            db.commit()
        check_rejection(executable, directory, archive, irc, ("Channel", "move"))
        account = archive.with_name("User.db")
        saved_account = directory / "saved-account.db"
        account.rename(saved_account)
        check_rejection(executable, directory, archive, irc, ("Channel", "move"))
        saved_account.rename(account)
        archive.rename(directory / "original-0.2.db")

        with closing(sqlite3.connect(archive)) as db:
            db.executescript(archive_0_3_schema())
        check_rejection(executable, directory, archive, irc, ("ChannelServer", "move"))
        archive.rename(directory / "original-0.3.db")

        schema = current_archive_schema()
        with closing(sqlite3.connect(archive)) as db:
            db.executescript(archive_before_mentions())
        check_rejection(executable, directory, archive, irc, ("ChannelServer.serverPassword", "move"))
        archive.rename(directory / "before-mentions.db")

        with closing(sqlite3.connect(archive)) as db:
            db.executescript(archive_before_server_password())
            db.execute("PRAGMA journal_mode=WAL")
        check_rejection(executable, directory, archive, irc, ("ChannelServer.serverPassword", "move"))
        archive.rename(directory / "before-server-password.db")

        with closing(sqlite3.connect(archive)) as db:
            db.executescript(archive_before_nickserv())
            db.execute("PRAGMA journal_mode=WAL")
        check_rejection(executable, directory, archive, irc, ("ChannelServer.nickServAccount", "move"))
        archive.rename(directory / "before-nickserv.db")

        with closing(sqlite3.connect(archive)) as db:
            db.executescript(archive_before_startup_commands())
            db.execute("PRAGMA journal_mode=WAL")
        check_rejection(executable, directory, archive, irc, ("ChannelServer.startupCommands", "move"))
        archive.rename(directory / "before-startup-commands.db")

        with closing(sqlite3.connect(archive)) as db:
            db.executescript(schema)
            db.execute("DROP INDEX UnreadMentionId")
            db.execute("ALTER TABLE Log DROP COLUMN mention")
        check_rejection(executable, directory, archive, irc, ("Log.mention", "move"))
        archive.rename(directory / "missing-mention-column.db")

        with closing(sqlite3.connect(archive)) as db:
            db.executescript(schema)
            db.execute("DROP TABLE ChannelKey")
        check_rejection(executable, directory, archive, irc, ("ChannelKey", "move"))
        archive.rename(directory / "before-key-storage.db")

        with closing(sqlite3.connect(archive)) as db:
            db.executescript(schema)
            db.execute("DROP INDEX UnreadMentionId")
            db.execute("ALTER TABLE Log DROP COLUMN incoming")
        check_rejection(executable, directory, archive, irc, ("Log", "move"))
        archive.rename(directory / "before-message-direction.db")

        for column in ("reason", "leftAt"):
            with closing(sqlite3.connect(archive)) as db:
                db.executescript(schema)
                db.execute(f"ALTER TABLE CollectionGap DROP COLUMN {column}")
            check_rejection(executable, directory, archive, irc, ("CollectionGap", "move"))
            archive.rename(directory / f"before-{column}.db")

        with closing(sqlite3.connect(archive)) as db:
            db.executescript(schema)
            db.execute("ALTER TABLE Log DROP COLUMN message")
        check_rejection(executable, directory, archive, irc, ("Log", "message", "move"))
        archive.rename(directory / "missing-column.db")

        for statement, name in (("DROP INDEX OpenCollectionGap", "CollectionGap"),
                                ("DROP INDEX ChannelMessageId", "ChannelMessageId"),
                                ("DROP INDEX LogIndex; CREATE INDEX LogIndex ON Log(userId)", "LogIndex"),
                                ("CREATE VIEW ExtraView AS SELECT idx FROM Log", "ExtraView"),
                                ("CREATE INDEX ExtraIndex ON Log(channel)", "ExtraIndex"),
                                ("DROP INDEX UnreadMentionId", "UnreadMentionId"),
                                ("DROP TRIGGER SubmissionUpdated", "SubmissionUpdated")):
            with closing(sqlite3.connect(archive)) as db:
                db.executescript(schema)
                db.executescript(statement)
            check_rejection(executable, directory, archive, irc, (name, "move"))
            archive.rename(directory / f"missing-{name}.db")

        for old, new, description in (
                ("message TEXT", "message TEXT CHECK(length(message) < 10)", "restricted-messages"),
                ("channel TEXT NOT NULL", "channel TEXT COLLATE NOCASE NOT NULL", "channel-collation"),
                ("PRIMARY KEY(userId, serverName, channel, submissionId)",
                 "PRIMARY KEY(userId, serverName, channel, submissionId) ON CONFLICT REPLACE", "duplicate-send")):
            check(old in schema, f"Missing fixture definition for {description}")
            with closing(sqlite3.connect(archive)) as db:
                db.executescript(schema.replace(old, new, 1))
            check_rejection(executable, directory, archive, irc, ("move",))
            archive.rename(directory / f"{description}.db")

        archive.touch()
        check_rejection(executable, directory, archive, irc, ("move",))
        archive.rename(directory / "empty-file.db")
        archive.write_bytes(b"This is not a SQLite database.")
        check_rejection(executable, directory, archive, irc, ())
        archive.rename(directory / "unreadable.db")
        with web_server(executable, directory, irc, values):
            history(login(values), [])
    finally:
        irc.close()
    print("PASS: incompatible accounts and archives rejected intact, account setup checks, and fresh-start sign-in")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-archive-startup-") as temp:
        run(args.executable.resolve(), Path(temp), args.openssl)
