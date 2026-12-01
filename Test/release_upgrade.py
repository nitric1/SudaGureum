"""Reject retained pre-0.9 archives and preserve the compatible web account."""

import argparse
from contextlib import closing
import hashlib
from pathlib import Path
import sqlite3
import tempfile

from archive_schema import pre_0_9_archive_schema
from archive_startup import check_rejection
from stage1_integration import certificate, check
from stage2_integration import MappingIrc
from stage3_auth import login, web_server
from stage3_history import prepare


def seed_older_archive(archive, values):
    """Seed only an absent disposable archive with retained user state."""
    if archive.exists():
        raise ValueError("Refuse to replace an existing archive fixture")
    user = values["user_id"]
    server = values["irc_server_name"]
    channel = values["irc_channel"]
    with closing(sqlite3.connect(archive)) as db:
        db.executescript(pre_0_9_archive_schema())
        db.execute(
            """INSERT INTO ChannelServer(userId,serverName,initialChannel,displayName,host,port,
                encoding,nickname,tls,registrationTimeoutSec,desiredConnection,originalProfile,startupCommands)
                VALUES(?,?,?,?,?,?,'UTF-8','Collector',0,10,1,1,'MODE Collector +i')""",
            (user, server, channel, "Retained profile", "127.0.0.1", values["irc_port"]),
        )
        saved = db.execute(
            """INSERT INTO Channel(userId,serverName,channel,desiredMembership,readPosition)
                VALUES(?,?,?,1,0)""",
            (user, server, channel),
        ).lastrowid
        db.execute("INSERT INTO ChannelKey(channelId,key) VALUES(?,'synthetic-key')", (saved,))
        for message, nickname, body, incoming in (
            (42, "Peer", "retained incoming", 1),
            (43, "Collector", "retained outgoing", 0),
        ):
            db.execute(
                """INSERT INTO Log(idx,userId,serverName,channel,logTime,nickname,logType,message,incoming)
                    VALUES(?,?,?,?,1,?,5,?,?)""",
                (message, user, server, channel, nickname, body, incoming),
            )
        db.execute("UPDATE Channel SET readPosition=42 WHERE idx=?", (saved,))
        db.execute(
            """INSERT INTO OutgoingSubmission(userId,serverName,channel,submissionId,text,state,nickname,archiveId)
                VALUES(?,?,?,?,?,1,'Collector',43)""",
            (user, server, channel, "1" * 32, "retained outgoing"),
        )
        db.execute("INSERT INTO CollectionState VALUES(?,?,?,1,2)", (user, server, channel))
        db.commit()


def run(executable, directory, openssl):
    certificate(directory, openssl)
    irc = MappingIrc()
    try:
        values = prepare(executable, directory, irc, directory, "#retained")
        archive = Path(values["data_path"]) / "Archive.db"
        account = archive.with_name("User.db")
        original_account = account.read_bytes()
        seed_older_archive(archive, values)
        original_archive = hashlib.sha256(archive.read_bytes()).digest()
        for setup in (False, True):
            check_rejection(
                executable, directory, archive, irc,
                ("ServerProfile", "No migration"), setup=setup,
            )
        retained = directory / "retained-Archive.db"
        archive.rename(retained)
        with web_server(executable, directory, irc, values):
            login(values)
        check(account.read_bytes() == original_account, "Compatible account changed")
        check(hashlib.sha256(retained.read_bytes()).digest() == original_archive,
              "Retained archive changed after choosing a fresh archive")
    finally:
        irc.close()
    print("PASS: pre-0.9 archive rejection preserves files and the compatible account authenticates with a fresh archive")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-archive-upgrade-") as temporary:
        run(args.executable.resolve(), Path(temporary), args.openssl)


if __name__ == "__main__":
    main()
