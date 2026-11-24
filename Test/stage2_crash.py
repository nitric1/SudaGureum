"""Recover a real submission after the peer receives it and the sender exits before SQLite commits."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from pathlib import Path
import socket
import sqlite3
import tempfile
import uuid

from stage1_integration import check
from stage1_send import SendingIrc, completed, csrf, submit
from stage2_integration import ping
from stage3_auth import certificate, login, request, web_server
from stage3_history import prepare
from stage5_collection import application


def crash_case(executable, directory, openssl):
    certificate(directory, openssl)
    irc = SendingIrc()
    try:
        values = prepare(executable, directory, irc, directory, '#send')
        archive = Path(values['data_path']) / 'Archive.db'
        identifier = uuid.uuid4().hex
        text = 'interrupted browser reply'
        with application(executable, directory, values, clean_exit=False) as process:
            irc.wait('Collector', 'JOIN :#send')
            ping(irc, irc.connections[0], 'Collector', 'ready-to-send')
            cookie = login(values)
            token = csrf(cookie)
            with closing(sqlite3.connect(archive)) as db:
                # Briefly widen the final transaction so the peer can terminate the process
                # before commit, independent of HTTP response timing. Only the test DB is affected.
                db.execute("""
                    CREATE TRIGGER delay_outgoing_commit BEFORE INSERT ON Log
                    WHEN NEW.message = 'interrupted browser reply' BEGIN
                        SELECT sum(i) FROM (WITH RECURSIVE n(i) AS
                            (SELECT 0 UNION ALL SELECT i+1 FROM n WHERE i<8000000) SELECT i FROM n);
                    END
                """)
                db.commit()
            with socket.create_connection(('127.0.0.1', irc.port), timeout=8) as peer:
                peer.sendall(b'USER peer 0 * :peer\r\nNICK Peer\r\nJOIN #send\r\n')
                irc.wait('Peer', 'JOIN #send')
                with peer.makefile('rb') as stream, ThreadPoolExecutor(max_workers=1) as worker:
                    post = worker.submit(submit, cookie, token, text, identifier)
                    for raw in stream:
                        if raw.decode().rstrip('\r\n') == f':Collector!test@localhost PRIVMSG #send :{text}':
                            process.kill()
                            process.wait(timeout=5)
                            break
                    else:
                        raise AssertionError('The peer disconnected before receiving the submission')
                    try:
                        check(post.result()[0] in (200, 202), 'The submission was rejected')
                    except OSError:
                        pass  # The process can exit before the HTTP response reaches the browser.
            check(len(irc.wire_messages()) == 1, 'Submission was transmitted more than once')
        with closing(sqlite3.connect(archive)) as db:
            row = db.execute('SELECT state, archiveId FROM OutgoingSubmission WHERE submissionId=?',
                             (identifier,)).fetchone()
            check(row == (0, None), f'Expected an unfinished reservation, got {row}')
            check(not db.execute('SELECT idx FROM Log WHERE message=?', (text,)).fetchall(),
                  'The interrupted transaction committed a sent history row')
            db.execute('DROP TRIGGER delay_outgoing_commit')
            db.commit()
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            result = completed(cookie, identifier, 'unknown')
            check(result['text'] == text, 'The draft was lost on restart')
            status, _, body = request(path='/history', cookie=cookie)
            check(status == 200 and text in body and 'unknown' in body.lower(),
                  'The recovered attempt is missing from signed-in history')
            check(not irc.wire_messages(), 'Restart or reading the result retransmitted the message')
    finally:
        irc.close()
    print('PASS: one peer receipt before process termination, SQLite rollback, unknown history and draft after restart')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(('127.0.0.1', 44444)) != 0, 'Port 44444 must be unused')
    with tempfile.TemporaryDirectory(prefix='sudagureum-send-crash-') as temporary:
        crash_case(args.executable.resolve(), Path(temporary), args.openssl)


if __name__ == '__main__':
    main()
