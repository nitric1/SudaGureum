"""Exercise live history in Chromium with an independent IRC peer and temporary archives."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import tempfile
import time

from stage1_integration import check
from stage1_send import Peer, SendingIrc
from stage2_integration import eventually
from stage3_auth import certificate, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


class BrowserIrc(SendingIrc):
    def send(self, conn, data):
        if data.startswith(b':Collector!test@localhost PRIVMSG #send :moderated reply\r\n'):
            if self.names.get(conn) == 'Peer':
                super().send(self.collector(), b':local 404 Collector #send :Channel is moderated\r\n')
            return
        super().send(conn, data)

    def collector(self):
        return next(conn for conn in reversed(self.connections) if self.names.get(conn) == 'Collector')


def legacy_archive(archive, values):
    # Version 0.1 archive before any browser submissions, with sparse IDs and one closed gap.
    key = (values['user_id'], values['irc_server_name'], values['irc_channel'])
    stamp = int(time.time()) - 3600
    first = 2**53 + 1
    archive.parent.mkdir(exist_ok=True)
    with closing(sqlite3.connect(archive)) as db:
        db.executescript("""
            CREATE TABLE Log(idx INTEGER PRIMARY KEY AUTOINCREMENT, userId TEXT NOT NULL,
                serverName TEXT NOT NULL, channel TEXT NOT NULL, logTime INTEGER NOT NULL,
                nickname TEXT, logType INTEGER NOT NULL, message TEXT);
            CREATE INDEX LogIndex ON Log(userId,serverName,channel,logTime DESC);
            CREATE TABLE CollectionState(userId TEXT NOT NULL, serverName TEXT NOT NULL,
                channel TEXT NOT NULL, state INTEGER NOT NULL, lastActivityTime INTEGER NOT NULL,
                PRIMARY KEY(userId,serverName,channel));
            CREATE TABLE CollectionGap(idx INTEGER PRIMARY KEY AUTOINCREMENT, userId TEXT NOT NULL,
                serverName TEXT NOT NULL, channel TEXT NOT NULL, afterMessageId INTEGER NOT NULL,
                stoppedAt INTEGER NOT NULL, resumedAt INTEGER, uncertainStart INTEGER NOT NULL);
            CREATE UNIQUE INDEX OpenCollectionGap ON CollectionGap(userId,serverName,channel)
                WHERE resumedAt IS NULL;
        """)
        db.executemany('INSERT INTO Log VALUES(?,?,?,?,?,?,5,?)',
                       ((first + 3*i, *key, stamp, 'Reader', f'prior {i:03}') for i in range(225)))
        db.execute('INSERT INTO CollectionGap(userId,serverName,channel,afterMessageId,stoppedAt,'
                   'resumedAt,uncertainStart) VALUES(?,?,?,?,?,?,0)', (*key, first + 42, stamp, stamp + 20))
        db.commit()


def browser(mode, irc, peer, values, archive, channel):
    script = Path(__file__).with_suffix('.cjs')
    env = dict(os.environ, SUDA_TEST_USER=values['user_id'], SUDA_TEST_PASSWORD=PASSWORD)
    with subprocess.Popen(['node', str(script), mode, channel], text=True, encoding='utf-8', env=env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            for line in process.stdout:
                command, *args = json.loads(line)
                result = None
                if command == 'messages':
                    for message in args:
                        peer.send(message)
                    with closing(sqlite3.connect(archive)) as db:
                        eventually(lambda: db.execute('SELECT 1 FROM Log WHERE message=?', (args[-1],)).fetchone(),
                                   'Peer message missing from archive')
                elif command == 'receipt':
                    expected = f':Collector!test@localhost PRIVMSG #send :{args[0]}'
                    eventually(lambda: expected in peer.transcript, 'Peer missed the browser message')
                    result = peer.transcript.count(expected)
                elif command == 'disconnect':
                    irc.hold_join = True
                    current = irc.collector()
                    current.shutdown(socket.SHUT_RDWR)
                    eventually(lambda: irc.collector() is not current, 'Collector did not reconnect', timeout=15)
                elif command == 'rejoin':
                    irc.hold_join = False
                    irc.confirm(irc.collector(), '#send')
                elif command == 'writes':
                    result = [line for nick, line in irc.wire_messages() if nick == 'Collector']
                else:
                    raise AssertionError(command)
                process.stdin.write(json.dumps(result) + '\n')
                process.stdin.flush()
            check(process.wait(timeout=10) == 0, f'Browser case {mode} failed')
        finally:
            if process.poll() is None:
                process.kill()


def run(args, directory, certificates, legacy):
    irc = BrowserIrc(echo=legacy)
    try:
        executable = args.executable.resolve()
        values = prepare(executable, directory, irc, certificates, '#send')
        archive = Path(values['data_path']) / 'Archive.db'
        if legacy:
            legacy_archive(archive, values)
        for mode in (('legacy' if legacy else 'empty'), 'reopened'):
            with web_server(executable, directory, irc, values):
                peer = Peer(irc, '#send')
                try:
                    browser(mode, irc, peer, values, archive, args.browser_channel)
                finally:
                    peer.close()
    finally:
        irc.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-live-browser-') as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        for legacy in (False, True):
            directory = root / ('legacy' if legacy else 'empty')
            directory.mkdir()
            run(args, directory, root, legacy)
