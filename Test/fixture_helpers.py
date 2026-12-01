"""Owned archive fixture builders for the definitive Conversation schema."""

from contextlib import contextmanager

from pathlib import Path

import sqlite3

SCHEMA = Path(__file__).with_name("archive_current.sql").read_text(encoding="utf-8-sig")

SQL = {'resolve': 'SELECT c.*,m.desiredMembership FROM Conversation c\n JOIN ServerProfile s ON s.userId=c.userId AND s.serverName=c.serverName\n LEFT JOIN ChannelMembership m ON m.conversationId=c.idx\n WHERE c.userId=:user AND c.serverName=:server AND c.idx=:conversation\n AND (:kind IS NULL OR c.kind=:kind)'}

def connect(file):
    db=sqlite3.connect(file, timeout=5, isolation_level=None)
    db.row_factory=sqlite3.Row
    db.execute("PRAGMA foreign_keys=ON")
    assert db.execute("PRAGMA foreign_keys").fetchone()[0]==1
    return db

@contextmanager
def transaction(db, write=True):
    db.execute("BEGIN IMMEDIATE" if write else "BEGIN")
    try:
        yield
        db.execute("COMMIT")
    except BaseException:
        db.execute("ROLLBACK")
        raise

def profile(db,user,server,original=0):
    db.execute("""INSERT INTO ServerProfile(userId,serverName,initialChannel,displayName,host,port,
      encoding,nickname,tls,registrationTimeoutSec,desiredConnection,originalProfile)
      VALUES(?,?,'#seed',?,'127.0.0.1',16667,'UTF-8','Collector',0,10,1,?)""",
      (user,server,server,original))

def resolve(db,user,server,conversation,kind=None):
    row=db.execute(SQL["resolve"],dict(user=user,server=server,conversation=conversation,kind=kind)).fetchone()
    if row is None: raise LookupError("conversation_not_found")
    return row

def ensure_channel(db,user,server,target,desired=1,idx=None):
    db.execute("""INSERT INTO Conversation(idx,userId,serverName,kind,target) VALUES(?,?,?,'channel',?)
      ON CONFLICT(userId,serverName,target) WHERE kind='channel' DO NOTHING""",(idx,user,server,target))
    c=db.execute("SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='channel' AND target=?",
                 (user,server,target)).fetchone()[0]
    db.execute("""INSERT INTO ChannelMembership(conversationId,desiredMembership) VALUES(?,?)
      ON CONFLICT(conversationId) DO UPDATE SET desiredMembership=excluded.desiredMembership""",(c,desired))
    return c

def canonical(nick,mapping):
    if mapping is None: raise ValueError("offline mapping has no folding authority")
    if mapping=="strict-rfc1459": mapping="rfc1459-strict"
    if mapping not in ("ascii","rfc1459","rfc1459-strict"): mapping="exact"
    key=nick
    if mapping!="exact":
        table={ord(c):ord(c)+32 for c in "ABCDEFGHIJKLMNOPQRSTUVWXYZ"}
        if mapping!="ascii": table.update({ord("["):ord("{"),ord("]"):ord("}"),ord("\\"):ord("|")})
        if mapping=="rfc1459": table[ord("^")]=ord("~")
        key=nick.translate(table)
    return mapping,key

def ensure_peer(db,user,server,nick,mapping):
    mapping,key=canonical(nick,mapping)
    db.execute("""INSERT INTO Conversation(userId,serverName,kind,target,caseMapping,foldedNickname)
      VALUES(?,?,'peer',?,?,?) ON CONFLICT(userId,serverName,caseMapping,foldedNickname)
      WHERE kind='peer' DO NOTHING""",(user,server,nick,mapping,key))
    return db.execute("""SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='peer'
      AND caseMapping=? AND foldedNickname=?""",(user,server,mapping,key)).fetchone()[0]

def insert_message(db,scope,text,incoming=1,mention=0,idx=None,log_type=5,stamp=100):
    user,server,c=scope
    resolve(db,user,server,c)
    return db.execute("""INSERT INTO Log(idx,conversationId,logTime,nickname,logType,message,incoming,mention)
      VALUES(?,?,?,'Sender',?,?,?,?)""",(idx,c,stamp,log_type,text,incoming,mention)).lastrowid
