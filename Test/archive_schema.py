"""Archive schemas for integration fixtures that seed stored conversations."""

from pathlib import Path


def archive_0_2_schema():
    return Path(__file__).with_name("archive_0_2.sql").read_text(encoding="utf-8")


def current_archive_schema():
    return archive_0_2_schema() + """
        CREATE TABLE ChannelServer (
            userId TEXT NOT NULL, serverName TEXT NOT NULL, initialChannel TEXT NOT NULL,
            PRIMARY KEY (userId, serverName)
        );
        CREATE TABLE Channel (
            idx INTEGER PRIMARY KEY AUTOINCREMENT,
            userId TEXT NOT NULL, serverName TEXT NOT NULL, channel TEXT NOT NULL,
            desiredMembership INTEGER NOT NULL, readPosition INTEGER NOT NULL,
            UNIQUE (userId, serverName, channel)
        );
        CREATE TABLE ChannelKey (
            channelId INTEGER PRIMARY KEY, key TEXT NOT NULL
        );
        ALTER TABLE CollectionGap ADD COLUMN reason INTEGER NOT NULL DEFAULT 0;
        ALTER TABLE CollectionGap ADD COLUMN leftAt INTEGER;
        ALTER TABLE Log ADD COLUMN incoming INTEGER NOT NULL DEFAULT 1;
    """
