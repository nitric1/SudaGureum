-- Shared archive for owned channel and peer conversations.
PRAGMA foreign_keys=ON;
CREATE TABLE ServerProfile (
 userId TEXT NOT NULL, serverName TEXT NOT NULL,
 initialChannel TEXT NOT NULL, displayName TEXT NOT NULL, host TEXT NOT NULL, port INTEGER NOT NULL,
 encoding TEXT NOT NULL, nickname TEXT NOT NULL, tls INTEGER NOT NULL, caFile TEXT,
 registrationTimeoutSec INTEGER NOT NULL, desiredConnection INTEGER NOT NULL, originalProfile INTEGER NOT NULL,
 serverPassword TEXT NOT NULL DEFAULT '', passwordRevision TEXT NOT NULL DEFAULT '',
 nickServAccount TEXT NOT NULL DEFAULT '', nickServPassword TEXT NOT NULL DEFAULT '', nickServRevision TEXT NOT NULL DEFAULT '',
 startupCommands TEXT NOT NULL DEFAULT '',
 PRIMARY KEY(userId,serverName)
);
CREATE UNIQUE INDEX OriginalServerProfile ON ServerProfile(userId) WHERE originalProfile=1;
CREATE TABLE Conversation (
 idx INTEGER PRIMARY KEY AUTOINCREMENT CHECK(idx>0),
 userId TEXT NOT NULL, serverName TEXT NOT NULL,
 kind TEXT NOT NULL CHECK(kind IN ('channel','peer')),
 target TEXT NOT NULL CHECK(length(target)>0),
 readPosition INTEGER NOT NULL DEFAULT 0 CHECK(readPosition>=0),
 caseMapping TEXT, foldedNickname TEXT,
 UNIQUE(idx,kind),
 FOREIGN KEY(userId,serverName) REFERENCES ServerProfile(userId,serverName),
 CHECK((kind='channel' AND caseMapping IS NULL AND foldedNickname IS NULL) OR
       (kind='peer' AND caseMapping IS NOT NULL AND caseMapping IN ('ascii','rfc1459','rfc1459-strict','exact')
        AND foldedNickname IS NOT NULL AND length(foldedNickname)>0))
);
-- Channel identity preserves the current binary saved-name identity.
CREATE UNIQUE INDEX ChannelIdentity ON Conversation(userId,serverName,target) WHERE kind='channel';
CREATE UNIQUE INDEX PeerIdentity ON Conversation(userId,serverName,caseMapping,foldedNickname) WHERE kind='peer';
CREATE INDEX OwnedConversation ON Conversation(userId,serverName,kind,idx);
CREATE TABLE ChannelMembership (
 conversationId INTEGER PRIMARY KEY, kind TEXT NOT NULL DEFAULT 'channel' CHECK(kind='channel'),
 desiredMembership INTEGER NOT NULL CHECK(desiredMembership IN (0,1)),
 FOREIGN KEY(conversationId,kind) REFERENCES Conversation(idx,kind)
);
CREATE TABLE ChannelKey (
 conversationId INTEGER PRIMARY KEY REFERENCES ChannelMembership(conversationId), key TEXT NOT NULL
);
CREATE TABLE Log (
 idx INTEGER PRIMARY KEY AUTOINCREMENT CHECK(idx>0),
 conversationId INTEGER NOT NULL REFERENCES Conversation(idx),
 logTime INTEGER NOT NULL, nickname TEXT NOT NULL DEFAULT '',
 logType INTEGER NOT NULL CHECK(logType BETWEEN 0 AND 5), message TEXT NOT NULL DEFAULT '',
 incoming INTEGER NOT NULL DEFAULT 1 CHECK(incoming IN (0,1)),
 mention INTEGER NOT NULL DEFAULT 0 CHECK(mention IN (0,1)),
 UNIQUE(conversationId,idx), CHECK(mention=0 OR (incoming=1 AND logType=5))
);
CREATE INDEX LogIndex ON Log(conversationId,logTime DESC);
CREATE INDEX ConversationMessageId ON Log(conversationId,logType,idx);
CREATE INDEX UnreadIncomingMessage ON Log(conversationId,idx) WHERE incoming=1 AND logType=5;
CREATE INDEX UnreadMentionId ON Log(conversationId,idx) WHERE mention=1 AND incoming=1 AND logType=5;
CREATE TABLE OutgoingSubmission (
 conversationId INTEGER NOT NULL REFERENCES Conversation(idx), submissionId TEXT NOT NULL,
 text TEXT NOT NULL, state INTEGER NOT NULL CHECK(state BETWEEN 0 AND 4),
 nickname TEXT NOT NULL DEFAULT '', archiveId INTEGER, error TEXT NOT NULL DEFAULT '',
 echoAttempt TEXT NOT NULL DEFAULT '', echoMatched INTEGER NOT NULL DEFAULT 0 CHECK(echoMatched IN (0,1)),
 CHECK(echoMatched=0 OR (echoAttempt<>'' AND archiveId IS NOT NULL)),
 PRIMARY KEY(conversationId,submissionId), UNIQUE(conversationId,archiveId),
 FOREIGN KEY(conversationId,archiveId) REFERENCES Log(conversationId,idx)
);
CREATE TABLE OutgoingEcho (
 conversationId INTEGER NOT NULL, attempt TEXT NOT NULL, sendOrder INTEGER NOT NULL CHECK(sendOrder>0),
 submissionId TEXT NOT NULL, nickname TEXT NOT NULL, text TEXT NOT NULL,
 PRIMARY KEY(conversationId,attempt,sendOrder),
 FOREIGN KEY(conversationId,submissionId) REFERENCES OutgoingSubmission(conversationId,submissionId)
);
CREATE INDEX PendingOutgoingEcho ON OutgoingEcho(conversationId,attempt,text,sendOrder);
CREATE TABLE SubmissionChange (
 revision INTEGER PRIMARY KEY AUTOINCREMENT,
 conversationId INTEGER NOT NULL, submissionId TEXT NOT NULL,
 UNIQUE(conversationId,submissionId),
 FOREIGN KEY(conversationId,submissionId) REFERENCES OutgoingSubmission(conversationId,submissionId)
);
CREATE INDEX ChangedSubmission ON SubmissionChange(conversationId,revision);
CREATE TRIGGER SubmissionInserted AFTER INSERT ON OutgoingSubmission BEGIN
 INSERT OR REPLACE INTO SubmissionChange(conversationId,submissionId) VALUES(NEW.conversationId,NEW.submissionId);
END;
CREATE TRIGGER SubmissionUpdated AFTER UPDATE OF state,error,archiveId ON OutgoingSubmission BEGIN
 INSERT OR REPLACE INTO SubmissionChange(conversationId,submissionId) VALUES(NEW.conversationId,NEW.submissionId);
END;
CREATE TABLE CollectionState (
 conversationId INTEGER PRIMARY KEY REFERENCES ChannelMembership(conversationId),
 state INTEGER NOT NULL CHECK(state BETWEEN 0 AND 4), lastActivityTime INTEGER NOT NULL
);
CREATE TABLE CollectionGap (
 idx INTEGER PRIMARY KEY AUTOINCREMENT CHECK(idx>0),
 conversationId INTEGER NOT NULL REFERENCES ChannelMembership(conversationId),
 afterMessageId INTEGER NOT NULL CHECK(afterMessageId>=0),
 stoppedAt INTEGER NOT NULL, resumedAt INTEGER,
 uncertainStart INTEGER NOT NULL CHECK(uncertainStart IN (0,1)),
 reason INTEGER NOT NULL DEFAULT 0 CHECK(reason IN (0,1)), leftAt INTEGER
);
CREATE INDEX ConversationGapId ON CollectionGap(conversationId,idx);
CREATE UNIQUE INDEX OpenCollectionGap ON CollectionGap(conversationId) WHERE resumedAt IS NULL;
CREATE TRIGGER ConversationIdentityImmutable BEFORE UPDATE OF userId,serverName,kind,target,caseMapping,foldedNickname ON Conversation
 WHEN NEW.userId IS NOT OLD.userId OR NEW.serverName IS NOT OLD.serverName OR NEW.kind IS NOT OLD.kind
 OR NEW.target IS NOT OLD.target OR NEW.caseMapping IS NOT OLD.caseMapping OR NEW.foldedNickname IS NOT OLD.foldedNickname
 BEGIN SELECT RAISE(ABORT,'immutable conversation identity'); END;
CREATE TRIGGER InitialReadBoundary BEFORE INSERT ON Conversation WHEN NEW.readPosition<>0
 BEGIN SELECT RAISE(ABORT,'initial read boundary must be zero'); END;
CREATE TRIGGER ReadBoundary BEFORE UPDATE OF readPosition ON Conversation
 WHEN NEW.readPosition<OLD.readPosition OR (NEW.readPosition<>0 AND NOT EXISTS(
  SELECT 1 FROM Log WHERE conversationId=NEW.idx AND idx=NEW.readPosition AND logType=5))
 BEGIN SELECT RAISE(ABORT,'invalid conversation read boundary'); END;
CREATE TRIGGER LogIdentityImmutable BEFORE UPDATE OF idx,conversationId ON Log
 WHEN NEW.idx IS NOT OLD.idx OR NEW.conversationId IS NOT OLD.conversationId
 BEGIN SELECT RAISE(ABORT,'immutable log identity'); END;
CREATE TRIGGER LogBoundaryDelete BEFORE DELETE ON Log WHEN EXISTS(
 SELECT 1 FROM Conversation WHERE idx=OLD.conversationId AND readPosition=OLD.idx)
 OR EXISTS(SELECT 1 FROM CollectionGap WHERE conversationId=OLD.conversationId AND afterMessageId=OLD.idx)
 BEGIN SELECT RAISE(ABORT,'log is a retained boundary'); END;
CREATE TRIGGER LogBoundaryType BEFORE UPDATE OF logType ON Log WHEN NEW.logType<>5 AND (
 EXISTS(SELECT 1 FROM Conversation WHERE idx=OLD.conversationId AND readPosition=OLD.idx)
 OR EXISTS(SELECT 1 FROM CollectionGap WHERE conversationId=OLD.conversationId AND afterMessageId=OLD.idx))
 BEGIN SELECT RAISE(ABORT,'message is a retained boundary'); END;
CREATE TRIGGER PeerMentionInserted BEFORE INSERT ON Log WHEN NEW.mention<>0 AND
 (SELECT kind FROM Conversation WHERE idx=NEW.conversationId)<>'channel'
 BEGIN SELECT RAISE(ABORT,'peer messages are not channel mentions'); END;
CREATE TRIGGER PeerMentionUpdated BEFORE UPDATE OF mention ON Log WHEN NEW.mention<>0 AND
 (SELECT kind FROM Conversation WHERE idx=NEW.conversationId)<>'channel'
 BEGIN SELECT RAISE(ABORT,'peer messages are not channel mentions'); END;
CREATE TRIGGER LinkedMessageInserted BEFORE INSERT ON OutgoingSubmission WHEN NEW.archiveId IS NOT NULL AND NOT EXISTS(
 SELECT 1 FROM Log WHERE conversationId=NEW.conversationId AND idx=NEW.archiveId AND logType=5 AND message=NEW.text)
 BEGIN SELECT RAISE(ABORT,'invalid linked send message'); END;
CREATE TRIGGER LinkedMessageUpdated BEFORE UPDATE OF archiveId,text ON OutgoingSubmission WHEN NEW.archiveId IS NOT NULL AND NOT EXISTS(
 SELECT 1 FROM Log WHERE conversationId=NEW.conversationId AND idx=NEW.archiveId AND logType=5 AND message=NEW.text)
 BEGIN SELECT RAISE(ABORT,'invalid linked send message'); END;
CREATE TRIGGER GapBoundaryInserted BEFORE INSERT ON CollectionGap WHEN NEW.afterMessageId<>0 AND NOT EXISTS(
 SELECT 1 FROM Log WHERE conversationId=NEW.conversationId AND idx=NEW.afterMessageId AND logType=5)
 BEGIN SELECT RAISE(ABORT,'invalid collection gap boundary'); END;
CREATE TRIGGER GapBoundaryUpdated BEFORE UPDATE OF conversationId,afterMessageId ON CollectionGap WHEN NEW.afterMessageId<>0 AND NOT EXISTS(
 SELECT 1 FROM Log WHERE conversationId=NEW.conversationId AND idx=NEW.afterMessageId AND logType=5)
 BEGIN SELECT RAISE(ABORT,'invalid collection gap boundary'); END;

