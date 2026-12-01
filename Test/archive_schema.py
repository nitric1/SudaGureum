"""Archive schemas for integration fixtures that seed stored conversations."""

from pathlib import Path


def archive_0_2_schema():
    return Path(__file__).with_name("archive_0_2.sql").read_text(encoding="utf-8")


def archive_0_3_schema():
    return archive_0_2_schema() + """
        CREATE TABLE ChannelServer (
            userId TEXT NOT NULL, serverName TEXT NOT NULL, initialChannel TEXT NOT NULL,
            PRIMARY KEY (userId, serverName)
        );
    """ + channel_schema()


def pre_0_9_archive_schema():
    return archive_before_startup_commands() + """
        ALTER TABLE ChannelServer ADD COLUMN startupCommands TEXT NOT NULL DEFAULT '';
    """


def archive_before_startup_commands():
    return archive_before_nickserv() + """
        ALTER TABLE ChannelServer ADD COLUMN nickServAccount TEXT NOT NULL DEFAULT '';
        ALTER TABLE ChannelServer ADD COLUMN nickServPassword TEXT NOT NULL DEFAULT '';
        ALTER TABLE ChannelServer ADD COLUMN nickServRevision TEXT NOT NULL DEFAULT '';
    """


def archive_before_nickserv():
    return archive_before_server_password() + """
        ALTER TABLE ChannelServer ADD COLUMN serverPassword TEXT NOT NULL DEFAULT '';
        ALTER TABLE ChannelServer ADD COLUMN passwordRevision TEXT NOT NULL DEFAULT '';
    """


def archive_before_server_password():
    return archive_before_mentions() + """
        ALTER TABLE Log ADD COLUMN mention INTEGER NOT NULL DEFAULT 0;
        CREATE UNIQUE INDEX UnreadMentionId ON Log (userId, idx) WHERE mention = 1 AND incoming = 1 AND logType = 5;
    """


def archive_before_mentions():
    return archive_0_2_schema() + """
        CREATE TABLE ChannelServer (
            userId TEXT NOT NULL, serverName TEXT NOT NULL, initialChannel TEXT NOT NULL,
            displayName TEXT NOT NULL, host TEXT NOT NULL, port INTEGER NOT NULL,
            encoding TEXT NOT NULL, nickname TEXT NOT NULL, tls INTEGER NOT NULL, caFile TEXT,
            registrationTimeoutSec INTEGER NOT NULL, desiredConnection INTEGER NOT NULL, originalProfile INTEGER NOT NULL,
            PRIMARY KEY (userId, serverName)
        );
        CREATE UNIQUE INDEX OriginalServerProfile ON ChannelServer(userId) WHERE originalProfile = 1;
    """ + channel_schema()


def channel_schema():
    return """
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


def current_archive_schema():
    """Definitive 0.9 schema; historical builders above are rejection fixtures only."""
    return Path(__file__).with_name("archive_current.sql").read_text(encoding="utf-8-sig")
