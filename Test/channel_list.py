"""Check first startup, persistent channel choices, and authenticated list access."""

import argparse
from contextlib import closing
from html import escape
from pathlib import Path
import sqlite3
import tempfile

from fixture_sql import connect_archive, seed_log
from stage1_integration import certificate, check
from stage2_integration import MappingIrc, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage5_collection import application


def channel_rows(archive, values):
    with closing(connect_archive(archive)) as db:
        return db.execute("SELECT c.idx,c.target,m.desiredMembership,c.readPosition FROM Conversation c JOIN ChannelMembership m ON m.conversationId=c.idx WHERE c.userId=? AND c.serverName=? AND c.kind='channel' ORDER BY c.idx",
                          (values["user_id"], values["irc_server_name"])).fetchall()


def run(executable, directory, openssl):
    certificate(directory, openssl)
    irc = MappingIrc()
    try:
        channel = "#catalog<&>"
        values = prepare(executable, directory, irc, directory, channel)
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            status, headers, body = request(path="/channels", cookie=cookie)
            check(status == 200 and headers.get("Cache-Control") == "no-store", (status, headers))
            check(escape(channel) in body, "Configured channel missing from the signed-in list")
            records = channel_rows(archive, values)
            check(len(records) == 1 and records[0][1:] == (channel, 1, 0), records)
            first_id = records[0][0]
            sign_out(cookie)
            status, _, body = request(path="/channels", cookie=cookie)
            check(status in (303, 401) and escape(channel) not in body, "Signed-out channel list was exposed")

        with closing(connect_archive(archive)) as db, db:
            seed_log(db, 42, values['user_id'], values['irc_server_name'], channel, 1, 'Peer', 5, 'Stored conversation', 1, 0)
            db.execute('UPDATE Conversation SET readPosition=42 WHERE idx=?', (first_id,))
        # The config is only a seed. The original channel still joins on the next start.
        changed = dict(values, irc_channel="#changed")
        with irc.changed:
            irc.frames.clear()
        with application(executable, directory, changed):
            irc.wait("Collector", f"JOIN :{channel}")
            conn = irc.connections[-1]
            ping(irc, conn, "Collector", "catalog-restored")
            check(("Collector", "JOIN :#changed") not in irc.frames, irc.frames)
            check(channel_rows(archive, values) == [(first_id, channel, 1, 42)], "Channel metadata was reset")

        with closing(connect_archive(archive)) as db, db:
            db.execute('UPDATE ChannelMembership SET desiredMembership=0 WHERE conversationId=?', (first_id,))
        with irc.changed:
            irc.frames.clear()
        with application(executable, directory, changed):
            irc.wait("Collector", "NICK :Collector")
            ping(irc, irc.connections[-1], "Collector", "empty-membership")
            check(not any(line.startswith("JOIN ") for _, line in irc.frames), irc.frames)
            cookie = login(values)
            status, _, body = request(path="/channels", cookie=cookie)
            check(status == 200 and escape(channel) in body and "#changed" not in body, body)
            check(channel_rows(archive, values) == [(first_id, channel, 0, 42)], "Archived channel was reseeded")
    finally:
        irc.close()
    print("PASS: initial channel, private list, stable ID and read position, changed config, and empty autojoin list")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-channels-") as temporary:
        run(args.executable.resolve(), Path(temporary), args.openssl)
