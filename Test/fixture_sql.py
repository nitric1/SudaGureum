"""SQL seed helpers for service fixtures using the definitive archive schema.

Keep fixture tuple results and explicit commit behavior while enabling real foreign
keys. Archive-only identities are inert; never create a live synthetic endpoint.
"""
import re

from fixture_helpers import connect, ensure_channel, profile, resolve


def connect_archive(file, timeout=5):
    db = connect(file)
    db.execute(f"PRAGMA busy_timeout={int(timeout * 1000)}")
    db.row_factory = None
    db.isolation_level = ""
    return db


def seed_config(db, values):
    """Seed the configured original profile before any pre-start archive rows."""
    user, server = values["user_id"], values["irc_server_name"]
    profile(db, user, server, original=1)
    db.execute("""UPDATE ServerProfile SET initialChannel=?,displayName=?,host=?,port=?,
        encoding=?,nickname=?,tls=?,caFile=?,registrationTimeoutSec=?
        WHERE userId=? AND serverName=?""",
        (values["irc_channel"], server, values["irc_host"], int(values["irc_port"]),
         "UTF-8", values["irc_nickname"],
         int(str(values["irc_tls"]).lower() == "true"), values.get("irc_ca_file"),
         int(values.get("irc_connect_timeout_sec", 30)), user, server))
    return ensure_channel(db, user, server, values["irc_channel"])


def seed_channel(db, user, server, target, desired=0, idx=None):
    if not db.execute("SELECT 1 FROM ServerProfile WHERE userId=? AND serverName=?",
                      (user, server)).fetchone():
        profile(db, user, server)
        db.execute("UPDATE ServerProfile SET desiredConnection=0 WHERE userId=? AND serverName=?",
                   (user, server))
    result = ensure_channel(db, user, server, target, desired=desired, idx=idx)
    if idx is not None:
        assert result == idx, "Fixture conversation ID collided with an existing identity"
    return result


def channel_id(db, user, server, target):
    """Resolve or seed an archive-only channel, retaining existing membership."""
    row = db.execute("""SELECT idx FROM Conversation WHERE userId=? AND serverName=?
        AND kind='channel' AND target=?""", (user, server, target)).fetchone()
    result = row[0] if row else seed_channel(db, user, server, target)
    resolve(db, user, server, result, "channel")
    return result


def seed_log(db, idx, user, server, target, stamp, nickname, kind, text, incoming=1, mention=0):
    conversation = channel_id(db, user, server, target)
    return db.execute("""INSERT INTO Log(idx,conversationId,logTime,nickname,logType,message,incoming,mention)
        VALUES(?,?,?,?,?,?,?,?)""", (idx, conversation, stamp, nickname, kind, text, incoming, mention))


def seed_logs(db, rows):
    for row in rows:
        seed_log(db, *row)


def seed_gap(db, user, server, target, anchor, stopped, resumed, uncertain, reason=0, left=None):
    conversation = channel_id(db, user, server, target)
    return db.execute("""INSERT INTO CollectionGap(conversationId,afterMessageId,stoppedAt,resumedAt,
        uncertainStart,reason,leftAt) VALUES(?,?,?,?,?,?,?)""",
        (conversation, anchor, stopped, resumed, uncertain, reason, left))


def seed_submission(db, user, server, target, identifier, text, state, error=""):
    conversation = channel_id(db, user, server, target)
    return db.execute("""INSERT INTO OutgoingSubmission(conversationId,submissionId,text,state,error)
        VALUES(?,?,?,?,?)""", (conversation, identifier, text, state, error))


def missing_archive_column(schema, table, column):
    """Construct rejection-only DDL without dangling CHECK/index/trigger references."""
    edits = {
        ("Log", "mention"): (
            (" mention INTEGER NOT NULL DEFAULT 0 CHECK(mention IN (0,1)),\n", ""),
            (", CHECK(mention=0 OR (incoming=1 AND logType=5))", "")),
        ("Log", "incoming"): (
            (" incoming INTEGER NOT NULL DEFAULT 1 CHECK(incoming IN (0,1)),\n", ""),
            ("CHECK(mention=0 OR (incoming=1 AND logType=5))", "CHECK(mention=0 OR logType=5)")),
        ("Log", "message"): ((", message TEXT NOT NULL DEFAULT ''", ""),),
        ("CollectionGap", "reason"): ((" reason INTEGER NOT NULL DEFAULT 0 CHECK(reason IN (0,1)), leftAt INTEGER", " leftAt INTEGER"),),
        ("CollectionGap", "leftAt"): ((", leftAt INTEGER", ""),),
    }
    for old, new in edits[table, column]:
        assert schema.count(old) == 1, (table, column, old)
        schema = schema.replace(old, new, 1)
    indexes = {"mention": ("UnreadMentionId",),
               "incoming": ("UnreadIncomingMessage", "UnreadMentionId")}
    triggers = {"mention": ("PeerMentionInserted", "PeerMentionUpdated"),
                "message": ("LinkedMessageInserted", "LinkedMessageUpdated")}
    if table == "Log":
        for name in indexes.get(column, ()):
            schema, count = re.subn(r"CREATE (?:UNIQUE )?INDEX " + name + r" .*?;\n", "", schema)
            assert count == 1, name
        for name in triggers.get(column, ()):
            schema, count = re.subn(r"CREATE TRIGGER " + name + r" .*?END;\n", "", schema, flags=re.S)
            assert count == 1, name
    return schema
