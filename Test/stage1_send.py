"""Verify browser message submissions against HTTPS, SQLite and an independent IRC peer."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
from pathlib import Path
import re
import socket
import sqlite3
import tempfile
import threading
import time
import uuid

from fixture_sql import connect_archive, seed_submission
from stage1_integration import LocalIrc, check
from stage2_integration import eventually, ping, rows
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_history import history, prepare


class SendingIrc(LocalIrc):
    def __init__(self, echo=False, hold_join=False):
        self.echo = echo
        self.hold_join = hold_join
        self.names = {}
        self.topics = {}
        super().__init__()

    def read(self, conn):
        user_seen = registered = False
        try:
            with conn.makefile('rb') as stream:
                for raw in stream:
                    line = raw.decode().rstrip('\r\n')
                    command, _, value = line.partition(' ')
                    if command == 'NICK':
                        self.names[conn] = value.lstrip(':')
                    elif command == 'USER':
                        user_seen = True
                    nickname = self.names.get(conn)
                    with self.changed:
                        self.frames.append((nickname, line))
                        self.changed.notify_all()
                    if nickname and user_seen and not registered:
                        registered = True
                        self.send(conn, f':local 001 {nickname} :Welcome\r\n'.encode())
                    if command == 'JOIN' and not self.hold_join:
                        self.confirm(conn, value.lstrip(':'))
                    elif command == 'PING':
                        self.send(conn, f':local PONG local :{value.lstrip(":")}\r\n'.encode())
                    elif command == 'TOPIC' and ' :' not in value:
                        channel = value.lstrip(':')
                        topic = self.topics.get(channel.lower(), '')
                        reply = f'332 {nickname} {channel} :{topic}' if topic else f'331 {nickname} {channel} :No topic'
                        self.send(conn, f':local {reply}\r\n'.encode())
                    elif command in ('PRIVMSG', 'TOPIC'):
                        if command == 'TOPIC':
                            channel, _, topic = value.partition(' :')
                            self.topics[channel.lower()] = topic
                        for other in list(self.connections):
                            if other is not conn or self.echo:
                                try:
                                    self.send(other, f':{nickname}!test@localhost {line}\r\n'.encode())
                                except OSError:
                                    pass
                    elif command == 'QUIT':
                        self.send(conn, b'ERROR :Closing link\r\n')
                        break
        except (OSError, UnicodeError):
            pass
        finally:
            conn.close()
            with self.changed:
                self.closed.append(conn)
                self.changed.notify_all()

    def confirm(self, conn, channel):
        self.send(conn, f':{self.names[conn]}!test@localhost JOIN :{channel}\r\n'.encode())

    def rename(self, conn, nickname):
        previous = self.names[conn]
        self.names[conn] = nickname
        self.send(conn, f':{previous}!test@localhost NICK :{nickname}\r\n'.encode())

    def wire_messages(self):
        with self.changed:
            return [(nick, line) for nick, line in self.frames if line.startswith('PRIVMSG ')]


class Peer:
    def __init__(self, irc, channel):
        self.irc = irc
        self.channel = channel
        self.transcript = []
        self.conn = socket.create_connection(('127.0.0.1', irc.port), timeout=3)
        self.conn.settimeout(None)
        self.conn.sendall(f'USER peer 0 * :peer\r\nNICK Peer\r\nJOIN {channel}\r\n'.encode())
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        irc.wait('Peer', f'JOIN {channel}')

    def read(self):
        try:
            with self.conn.makefile('rb') as stream:
                for raw in stream:
                    line = raw.decode().rstrip('\r\n')
                    if ' PRIVMSG ' in line:
                        self.transcript.append(line)
        except OSError:
            pass

    def send(self, text):
        self.conn.sendall(f'PRIVMSG {self.channel} :{text}\r\n'.encode())
        self.irc.wait('Peer', f'PRIVMSG {self.channel} :{text}')

    def close(self):
        self.conn.shutdown(socket.SHUT_RDWR)
        self.conn.close()
        self.reader.join(timeout=2)


def csrf(cookie):
    status, _, body = request(path='/history', cookie=cookie)
    check(status == 200, body)
    token = re.search(r'name="csrf" value="([a-f0-9]{64})"', body)
    check(token is not None and token.group(1) not in cookie, 'Missing independent CSRF token')
    check('script src="/history.js"' in body and 'Send to #send' in body, 'Composer entry point missing')
    return token.group(1)


def selected_conversation(cookie):
    status, _, body = request(path='/history', cookie=cookie)
    if status in (303, 401):
        # Authentication-negative fixtures still carry a well-formed arbitrary selector.
        return '1'
    check(status == 200, (status, body))
    selected = re.search(r'name="conversation" value="([1-9][0-9]*)"', body)
    check(selected is not None, 'Missing selected conversation ID')
    return selected.group(1)


def submit(cookie, token, text, submission_id=None):
    submission_id = submission_id or uuid.uuid4().hex
    status, headers, body = request('POST', '/send', {'conversation': selected_conversation(cookie), 'id': submission_id, 'text': text, 'csrf': token}, cookie)
    check(headers.get('Cache-Control') == 'no-store', headers)
    return status, json.loads(body), submission_id


def result(cookie, submission_id):
    status, headers, body = request(path='/submission?id=' + submission_id + '&conversation=' + selected_conversation(cookie), cookie=cookie)
    check(status == 200 and headers.get('Cache-Control') == 'no-store', (status, body))
    return json.loads(body)


def completed(cookie, submission_id, state='sent'):
    eventually(lambda: result(cookie, submission_id).get('state') != 'pending', 'Submission never completed')
    value = result(cookie, submission_id)
    check(value['state'] == state, value)
    return value


def send_case(executable, directory, certificates):
    irc = SendingIrc()
    values = prepare(executable, directory, irc, certificates, '#send')
    archive = Path(values['data_path']) / 'Archive.db'
    peer = None
    try:
        with web_server(executable, directory, irc, values) as conn:
            ping(irc, conn, 'Collector', 'joined')
            peer = Peer(irc, '#send')
            cookie = login(values)
            token = csrf(cookie)
            status, headers, script = request(path='/history.js', cookie=cookie)
            check(status == 200 and headers['Content-Type'].startswith('text/javascript') and 'SudaLive.request' in script,
                  'History script unavailable')
            unique = uuid.uuid4().hex
            with ThreadPoolExecutor(max_workers=2) as executor:
                copies = list(executor.map(lambda _: submit(cookie, token, 'A: browser reply', unique), range(2)))
            check(all(value[0] in (200, 202) for value in copies), copies)
            sent = completed(cookie, unique)
            check(sent['archive_id'].isdigit(), sent)
            for _ in range(3):
                check(submit(cookie, token, 'A: browser reply', unique)[0] == 200, 'Duplicate did not return result')
                completed(cookie, unique)
            check(submit(cookie, token, 'changed text', unique)[0] == 409, 'Submission reuse changed text')
            eventually(lambda: len(peer.transcript) == 1, 'Independent peer did not receive A once')
            peer.send('B: peer reply')
            eventually(lambda: len(rows(archive)) == 2, 'A/B history missing')
            expected = [('Collector', 'A: browser reply'), ('Peer', 'B: peer reply')]
            history(cookie, expected)
            for _ in range(2):
                _, _, intentional = submit(cookie, token, 'identical intentional')
                completed(cookie, intentional)
                expected.append(('Collector', 'identical intentional'))
            irc.rename(conn, 'Renamed')
            ping(irc, conn, 'Renamed', 'after-nick')
            _, _, renamed = submit(cookie, token, 'new nickname')
            completed(cookie, renamed)
            expected.append(('Renamed', 'new nickname'))
            limit = 512 - len('PRIVMSG #send :\r\n'.encode())
            boundary = '구' * (limit // 3) + 'x' * (limit % 3)
            _, _, accepted = submit(cookie, token, boundary)
            completed(cookie, accepted)
            expected.append(('Renamed', boundary))
            baseline = irc.wire_messages()
            for text in ('', 'a\rb', 'a\nb', 'a\0b', '\x01ACTION hi\x01', boundary + 'x', '\ud800'):
                if text == '\ud800':
                    # Invalid UTF-8 arrives as form bytes, without Python encoding it first.
                    status = request('POST', '/send', f'id={uuid.uuid4().hex}&csrf={token}&conversation={selected_conversation(cookie)}&text=%FF', cookie,
                                     'application/x-www-form-urlencoded')[0]
                else:
                    status = submit(cookie, token, text)[0]
                check(status == 400, (repr(text), status))
            check(submit(cookie, '0' * 64, 'forged csrf')[0] == 403, 'Forged CSRF accepted')
            check(submit(None, token, 'anonymous')[0] == 401, 'Anonymous send accepted')
            check(submit('__Host-SudaGureumSession=' + '0' * 64, token, 'forged session')[0] == 401,
                  'Forged session accepted')
            other_cookie = login(values)
            check(submit(other_cookie, token, 'cross-session csrf')[0] == 403, 'Cross-session CSRF accepted')
            sign_out(other_cookie)
            check(submit(other_cookie, token, 'expired session')[0] == 401, 'Expired send accepted')
            check(request(path='/submission?id=' + unique, cookie=other_cookie)[0] == 401, 'Signed-out status leaked')
            # Client-supplied scope is rejected instead of selecting a different account/channel.
            status = request('POST', '/send?conversation=%23elsewhere', {'id': uuid.uuid4().hex, 'csrf': token, 'text': 'wrong'}, cookie)[0]
            check(status == 400, 'Send scope was accepted from a query')
            ping(irc, conn, 'Renamed', 'validation-finished')
            check(irc.wire_messages() == baseline, 'Rejected request reached the wire')
            history(cookie, expected)
            check(len(rows(archive)) == len(expected), 'Refresh or status duplicated history')
            # Simulate an unfinished durable reservation left by a previous process.
            interrupted = uuid.uuid4().hex
            with closing(connect_archive(archive)) as db:
                seed_submission(db, values['user_id'], values['irc_server_name'], '#send', interrupted, 'never replay', 0, '')
                db.commit()
        with web_server(executable, directory, irc, values):
            new_cookie = login(values)
            new_token = csrf(new_cookie)
            completed(new_cookie, interrupted, 'unknown')
            check(submit(new_cookie, new_token, 'A: browser reply', unique)[0] == 200, 'Restart lost deduplication')
            completed(new_cookie, unique)
            history(new_cookie, expected)
            check(not irc.wire_messages(), 'Restart/status dispatched a write')
    finally:
        if peer:
            peer.close()
        irc.close()
    print('PASS: independent peer A/B, concurrent/repeated IDs, intentional duplicates, nickname, UTF-8 byte limit,')
    print('      input/session/CSRF rejection, persisted history/results and crash reservation recovery without replay')


def before_join_case(executable, directory, certificates):
    irc = SendingIrc(hold_join=True)
    values = prepare(executable, directory, irc, certificates, '#send')
    archive = Path(values['data_path']) / 'Archive.db'
    try:
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            _, _, rejected = submit(cookie, token, 'before own JOIN')
            completed(cookie, rejected, 'failed')
            check(not irc.wire_messages() and not rows(archive), 'Unconfirmed membership allowed sending')
            irc.confirm(conn, '#send')
            ping(irc, conn, 'Collector', 'join-confirmed')
            completed(cookie, rejected, 'failed')
            check(not irc.wire_messages(), 'JOIN replayed a rejected submission')
            _, _, accepted = submit(cookie, token, 'explicit send after JOIN')
            completed(cookie, accepted)
            check(len(irc.wire_messages()) == len(rows(archive)) == 1, 'Explicit post-JOIN send missing')
    finally:
        irc.close()
    print('PASS: own JOIN required, rejected reservation does not replay on JOIN, explicit later send works')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(('127.0.0.1', 44444)) != 0, 'Port 44444 must be unused')
    with tempfile.TemporaryDirectory(prefix='sudagureum-send-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, run in (('ordinary', send_case), ('before-join', before_join_case)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)


if __name__ == '__main__':
    main()
