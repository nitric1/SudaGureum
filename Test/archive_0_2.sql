-- Archive schema created by SudaGureum 0.2.

CREATE TABLE Log (
    idx INTEGER PRIMARY KEY AUTOINCREMENT,
    userId TEXT NOT NULL,
    serverName TEXT NOT NULL,
    channel TEXT NOT NULL,
    logTime INTEGER NOT NULL,
    nickname TEXT,
    logType INTEGER NOT NULL,
    message TEXT
);

CREATE INDEX LogIndex ON Log (userId, serverName, channel, logTime DESC);

CREATE INDEX ChannelMessageId ON Log (userId, serverName, channel, logType, idx);

CREATE TABLE CollectionState (
    userId TEXT NOT NULL,
    serverName TEXT NOT NULL,
    channel TEXT NOT NULL,
    state INTEGER NOT NULL,
    lastActivityTime INTEGER NOT NULL,
    PRIMARY KEY (userId, serverName, channel)
);

CREATE TABLE CollectionGap (
    idx INTEGER PRIMARY KEY AUTOINCREMENT,
    userId TEXT NOT NULL,
    serverName TEXT NOT NULL,
    channel TEXT NOT NULL,
    afterMessageId INTEGER NOT NULL,
    stoppedAt INTEGER NOT NULL,
    resumedAt INTEGER,
    uncertainStart INTEGER NOT NULL
);

CREATE INDEX ChannelGapId ON CollectionGap (userId, serverName, channel, idx);

CREATE UNIQUE INDEX OpenCollectionGap ON CollectionGap (userId, serverName, channel) WHERE resumedAt IS NULL;

CREATE TABLE OutgoingSubmission (
    userId TEXT NOT NULL,
    serverName TEXT NOT NULL,
    channel TEXT NOT NULL,
    submissionId TEXT NOT NULL,
    text TEXT NOT NULL,
    state INTEGER NOT NULL,
    nickname TEXT NOT NULL DEFAULT '',
    archiveId INTEGER,
    error TEXT NOT NULL DEFAULT '',
    PRIMARY KEY(userId, serverName, channel, submissionId)
);

CREATE TABLE OutgoingEcho (
    userId TEXT NOT NULL,
    serverName TEXT NOT NULL,
    channel TEXT NOT NULL,
    attempt TEXT NOT NULL,
    sendOrder INTEGER NOT NULL,
    submissionId TEXT NOT NULL,
    nickname TEXT NOT NULL,
    text TEXT NOT NULL,
    PRIMARY KEY(userId, serverName, channel, attempt, sendOrder)
);

CREATE INDEX PendingOutgoingEcho ON OutgoingEcho (userId, serverName, channel, attempt, text, sendOrder);

CREATE INDEX OutgoingArchive ON OutgoingSubmission (userId, serverName, channel, archiveId);

CREATE TABLE SubmissionChange (
    revision INTEGER PRIMARY KEY AUTOINCREMENT,
    userId TEXT NOT NULL,
    serverName TEXT NOT NULL,
    channel TEXT NOT NULL,
    submissionId TEXT NOT NULL,
    UNIQUE(userId, serverName, channel, submissionId)
);

CREATE INDEX ChangedSubmission ON SubmissionChange (userId, serverName, channel, revision);

CREATE TRIGGER SubmissionInserted AFTER INSERT ON OutgoingSubmission
BEGIN
    INSERT OR REPLACE INTO SubmissionChange(userId, serverName, channel, submissionId) VALUES(NEW.userId, NEW.serverName, NEW.channel, NEW.submissionId);
END;

CREATE TRIGGER SubmissionUpdated AFTER UPDATE OF state, error, archiveId ON OutgoingSubmission
BEGIN
    INSERT OR REPLACE INTO SubmissionChange(userId, serverName, channel, submissionId) VALUES(NEW.userId, NEW.serverName, NEW.channel, NEW.submissionId);
END;
