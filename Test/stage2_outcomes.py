"""Verify bounded IRC response attribution and durable send outcomes."""

import argparse
from contextlib import closing
import json
from pathlib import Path
import sqlite3
import tempfile
import time

from stage1_integration import check
from stage1_send import Peer, SendingIrc, completed, csrf, result, selected_conversation, submit
from stage2_integration import eventually, ping, rows
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_history import prepare


class FeedbackIrc(SendingIrc):
    def __init__(self, labels=False):
        self.labels = labels
        self.auto_pong = False
        self.barriers = []
        self.labels_seen = []
        super().__init__()

    def read(self, conn):
        user_seen = registered = False
        try:
            with conn.makefile('rb') as stream:
                for raw in stream:
                    line = raw.decode().rstrip('\r\n')
                    plain = line
                    label = ''
                    if line.startswith('@'):
                        tags, _, plain = line.partition(' ')
                        label = dict(tag.partition('=')[::2] for tag in tags[1:].split(';')).get('label', '')
                    command, _, value = plain.partition(' ')
                    if command == 'NICK':
                        self.names[conn] = value.lstrip(':')
                    elif command == 'USER':
                        user_seen = True
                    nick = self.names.get(conn)
                    with self.changed:
                        self.frames.append((nick, plain))
                        self.changed.notify_all()
                    if command == 'CAP' and value == 'LS :302' and self.labels:
                        self.send(conn, b':local CAP * LS * :batch\r\n:local CAP * LS :labeled-response\r\n')
                    elif command == 'CAP' and value.startswith('REQ ') and self.labels:
                        self.send(conn, f':local CAP * ACK :{value[4:].lstrip(":")}\r\n'.encode())
                    if nick and user_seen and not registered:
                        registered = True
                        self.send(conn, f':local 001 {nick} :Welcome\r\n'.encode())
                    if command == 'JOIN':
                        self.confirm(conn, value.lstrip(':'))
                    elif command == 'PRIVMSG':
                        self.labels_seen.append(label)
                    elif command == 'PING':
                        token = value.lstrip(':')
                        self.barriers.append(token)
                        if self.auto_pong:
                            self.pong(conn, token)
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

    def pong(self, conn, token):
        self.send(conn, f':local PONG local :{token}\r\n'.encode())

    def barrier(self, index):
        eventually(lambda: len(self.barriers) > index, 'Response barrier missing')
        return self.barriers[index]

    def reject(self, conn, text='Cannot send to channel', label=''):
        tag = f'@label={label} ' if label else ''
        self.send(conn, f'{tag}:local 404 {self.names[conn]} #send :{text}\r\n'.encode())


def settled(cookie, identifier, state):
    eventually(lambda: result(cookie, identifier)['state'] == state and
               not result(cookie, identifier)['feedback_pending'], 'Send result did not settle')
    return result(cookie, identifier)


def availability(cookie, revision='0'):
    status, _, body = request(path='/send-availability?conversation=' + selected_conversation(cookie) + '&after=' + revision, cookie=cookie)
    check(status == 200, body)
    return json.loads(body)


class RejectFirstIrc(SendingIrc):
    def __init__(self):
        self.rejected = False
        super().__init__(echo=True)

    def send(self, conn, data):
        if data.startswith(b':Collector!test@localhost PRIVMSG ') and len(self.wire_messages()) == 1:
            if not self.rejected:
                self.rejected = True
                super().send(self.connections[0], b':local 404 Collector #send :First attempt rejected\r\n')
            return
        super().send(conn, data)


def retry_after_rejection(executable, directory, certificates):
    irc = RejectFirstIrc()
    values = prepare(executable, directory, irc, certificates, '#send')
    archive = Path(values['data_path']) / 'Archive.db'
    peer = None
    try:
        with web_server(executable, directory, irc, values) as conn:
            peer = Peer(irc, '#send')
            cookie = login(values)
            token = csrf(cookie)
            text = 'same text after rejection'
            _, _, rejected = submit(cookie, token, text)
            settled(cookie, rejected, 'failed')
            check(not peer.transcript, 'Peer received the rejected attempt')
            _, _, retried = submit(cookie, token, text)
            check(retried != rejected, 'Explicit retry reused the failed submission')
            settled(cookie, retried, 'sent')
            eventually(lambda: len(peer.transcript) == 1, 'Peer did not receive exactly one successful retry')
            ping(irc, conn, 'Collector', 'retry-echo-processed')
            with closing(sqlite3.connect(archive)) as db:
                check(db.execute('SELECT submissionId,state FROM OutgoingSubmission ORDER BY rowid').fetchall() ==
                      [(rejected, 2), (retried, 1)], 'Retry lost the distinct failed attempt')
                check(db.execute('SELECT count(*) FROM Log').fetchone()[0] == 2, 'Retry echo created duplicate history')
                check(not db.execute('SELECT submissionId FROM OutgoingEcho').fetchall(), 'Retry echo was not consumed')
                check(db.execute('SELECT count(*) FROM Log JOIN OutgoingSubmission ON archiveId=idx WHERE state=1').fetchone()[0] == 1,
                      'Retry did not have exactly one ordinary successful history row')
            body = request(path='/history', cookie=cookie)[2]
            check(f'data-submission-id="{rejected}" class="submission-detail" role="status">Send failed:' in body and
                  text in body,
                  'Later history hid the rejected attempt or its recoverable text')
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            settled(cookie, rejected, 'failed')
            settled(cookie, retried, 'sent')
            check(len(rows(archive)) == 2 and not irc.wire_messages(), 'Restart changed retry history or replayed a send')
    finally:
        if peer:
            peer.close()
        irc.close()
    print('PASS: rejected echo reservation discarded, same-text explicit retry echoed once, one peer receipt,')
    print('      one ordinary successful row, distinct failed/recoverable attempt and restart without replay')


def classic(executable, directory, certificates):
    irc = FeedbackIrc()
    values = prepare(executable, directory, irc, certificates, '#send')
    archive = Path(values['data_path']) / 'Archive.db'
    try:
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            _, _, first = submit(cookie, token, 'delayed rejection')
            first_barrier = irc.barrier(0)
            _, _, second = submit(cookie, token, 'serialized second')
            irc.pong(conn, 'unrelated')
            ping(irc, conn, 'Collector', 'after-unrelated-pong')
            check(len(irc.wire_messages()) == 1, 'Unrelated PONG released the next send')
            time.sleep(.2)
            irc.reject(conn)
            settled(cookie, first, 'failed')
            check(len(irc.wire_messages()) == 1, 'Rejection released a plain response window prematurely')
            irc.pong(conn, first_barrier)
            second_barrier = irc.barrier(1)
            irc.pong(conn, second_barrier)
            settled(cookie, second, 'sent')
            changed = availability(cookie)
            check(first in changed['changed_ids'] and second in changed['changed_ids'], changed)
            check(not availability(cookie, changed['revision'])['changed_ids'], 'Idle availability repeated draft lookups')
            newest = availability(cookie, '18446744073709551615')
            check(newest['revision'] == changed['revision'] and newest['changed_ids'] == [], newest)
            status, _, body = request(path='/send-availability?conversation=' + selected_conversation(cookie) + '&after=18446744073709551616', cookie=cookie)
            check(status == 400 and json.loads(body) == {'error': 'Invalid send revision.'}, (status, body))
            _, _, third = submit(cookie, token, 'missing PONG')
            irc.barrier(2)
            _, _, fourth = submit(cookie, token, 'after expired plain window')
            fourth_barrier = irc.barrier(3)  # A missing PONG must not block the channel forever.
            settled(cookie, third, 'sent')
            irc.reject(conn, 'late and ambiguous')
            irc.pong(conn, fourth_barrier)
            settled(cookie, fourth, 'unknown')
            check(result(cookie, third)['state'] == 'sent', 'Ambiguous error guessed an older outcome')
            check('not attributed' in availability(cookie)['feedback'], 'Ambiguous error lacked channel feedback')
            body = request(path='/history', cookie=cookie)[2]
            check('Send failed:' in body and 'Send outcome unknown' in body and 'id="history-attempts"' in body,
                  'Later history hid exceptional attempts')
            check(len(irc.wire_messages()) == len(rows(archive)) == 4, 'Outcome revisions changed wire/history multiplicity')
            # A failed final archive transaction cannot replay a completed wire write.
            irc.auto_pong = True
            with closing(sqlite3.connect(archive)) as db:
                db.execute("CREATE TRIGGER block_outgoing_log BEFORE INSERT ON Log WHEN NEW.nickname='Collector' "
                           "BEGIN SELECT RAISE(FAIL, 'injected final transaction loss'); END")
                db.commit()
            _, _, lost_commit = submit(cookie, token, 'write without archive commit')
            settled(cookie, lost_commit, 'unknown')
            check(result(cookie, lost_commit)['archive_id'] is None, 'Rolled-back archive row survived')
            check(len(irc.wire_messages()) == 5, 'Archive failure replayed a write')
            with closing(sqlite3.connect(archive)) as db:
                db.execute('DROP TRIGGER block_outgoing_log')
                db.execute("CREATE TRIGGER block_all_results BEFORE UPDATE OF state ON OutgoingSubmission "
                           "WHEN NEW.text='temporarily unwritable result' BEGIN SELECT RAISE(FAIL, 'temporary result outage'); END")
                db.commit()
            _, _, temporary_loss = submit(cookie, token, 'temporarily unwritable result')
            settled(cookie, temporary_loss, 'unknown')
            with closing(sqlite3.connect(archive)) as db:
                check(db.execute('SELECT state FROM OutgoingSubmission WHERE submissionId=?', (temporary_loss,)).fetchone()[0] == 0,
                      'Fixture did not prevent the fallback Unknown transaction')
                db.execute('DROP TRIGGER block_all_results')
                db.commit()
            settled(cookie, temporary_loss, 'unknown')
            with closing(sqlite3.connect(archive)) as db:
                check(db.execute('SELECT state FROM OutgoingSubmission WHERE submissionId=?', (temporary_loss,)).fetchone()[0] == 3,
                      'Storage recovery did not persist known uncertainty in the same process')
            check(len(irc.wire_messages()) == 6 and result(cookie, temporary_loss)['archive_id'] is None,
                  'Temporary result failure retried the wire or invented sent history')
            sign_out(cookie)
            check(request(path='/submission?id=' + first, cookie=cookie)[0] == 401, 'Signed-out result leaked')
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            settled(cookie, first, 'failed')
            settled(cookie, fourth, 'unknown')
            settled(cookie, lost_commit, 'unknown')
            body = request(path='/history', cookie=cookie)[2]
            check('delayed rejection' in body and 'write without archive commit' in body, 'Restart hid recoverable text')
            check(not irc.wire_messages(), 'Restart/status replayed an attempt')
    finally:
        irc.close()
    print('PASS: delayed rejection, matching barrier serialization, bounded missing PONG, ambiguous late feedback,')
    print('      outcome history/recovery, revision deltas, final transaction failure, restart and sign-out')


def labeled(executable, directory, certificates):
    irc = FeedbackIrc(labels=True)
    values = prepare(executable, directory, irc, certificates, '#send')
    try:
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            _, _, first = submit(cookie, token, 'older labeled send')
            first_barrier = irc.barrier(0)
            check(irc.labels_seen[0] == first_barrier, 'Negotiated label missing')
            check(len(first_barrier.encode()) <= 64, 'IRCv3 label exceeds its 64-byte limit')
            irc.send(conn, f'@label={first_barrier} :local ACK\r\n'.encode())
            settled(cookie, first, 'sent')
            _, _, second = submit(cookie, token, 'newer labeled send')
            second_barrier = irc.barrier(1)
            # A late label for the older send must never attach to the current window.
            irc.send(conn, f'@label={first_barrier} :local BATCH +late labeled-response\r\n'
                     f'@batch=late :local 404 Collector #send :older rejected\r\n:local BATCH -late\r\n'.encode())
            settled(cookie, first, 'failed')
            check(result(cookie, second)['state'] == 'sent' and result(cookie, second)['feedback_pending'],
                  'Older label altered the newer send')
            irc.send(conn, f'@label={second_barrier} :Collector!test@localhost PRIVMSG #send :newer labeled send\r\n'.encode())
            settled(cookie, second, 'sent')
            # Only an actual PRIVMSG failure may reject a submission on plain IRC.
            _, _, third = submit(cookie, token, 'unrelated FAIL JOIN')
            third_barrier = irc.barrier(2)
            irc.send(conn, b':local FAIL JOIN NEED_KEY #send :unrelated join failed\r\n')
            irc.pong(conn, third_barrier)
            settled(cookie, third, 'sent')
            # Escaped/duplicate unrelated tags and a legal large tag section cannot disconnect IRC.
            irc.send(conn, ('@example=' + 'x' * 6000 + ';other=old;other=new\\svalue :local NOTICE #send :tagged notice\r\n').encode())
            ping(irc, conn, 'Collector', 'after-large-tags')
            check(availability(cookie)['available'], 'Unrelated valid tags disconnected IRC')
            check(len(irc.wire_messages()) == 3, 'Correlated replies replayed a send')
            irc.auto_pong = True
            for index in range(66):
                _, _, newer = submit(cookie, token, 'later success ' + str(index))
                settled(cookie, newer, 'sent')
            irc.reject(conn, 'older label remains attributable', third_barrier)
            settled(cookie, third, 'failed')
            check(result(cookie, newer)['state'] == 'sent', 'Durable older label altered the latest send')
    finally:
        irc.close()
    print('PASS: multiline capability negotiation without message-tags, ACK/echo completion, late labeled batch')
    print('      rejection without misattribution, unrelated FAIL JOIN, escaped/duplicate and large tags')


def echo_evidence(executable, directory, certificates):
    irc = FeedbackIrc()
    values = prepare(executable, directory, irc, certificates, '#send')
    try:
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            _, _, older = submit(cookie, token, 'identical echo text')
            irc.pong(conn, irc.barrier(0))
            settled(cookie, older, 'sent')
            _, _, newer = submit(cookie, token, 'identical echo text')
            irc.barrier(1)
            irc.send(conn, b':Collector!test@localhost PRIVMSG #send :identical echo text\r\n')
            ping(irc, conn, 'Collector', 'older-echo-processed')
            conn.shutdown(2)
            settled(cookie, newer, 'unknown')
            check(result(cookie, older)['state'] == 'sent', 'Earlier identical echo was assigned to a newer send')
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            _, _, confirmed = submit(cookie, token, 'positive echo before disconnect')
            irc.barrier(2)
            irc.send(conn, b':Collector!test@localhost PRIVMSG #send :positive echo before disconnect\r\n')
            ping(irc, conn, 'Collector', 'positive-echo-processed')
            settled(cookie, confirmed, 'sent')
            conn.shutdown(2)
            eventually(lambda: not availability(cookie)['available'], 'Echo fixture did not disconnect')
            settled(cookie, confirmed, 'sent')
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            settled(cookie, confirmed, 'sent')
            check(not irc.wire_messages(), 'Positive echo recovery replayed a send')
    finally:
        irc.close()
    print('PASS: exact identical-send echo correlation and positive echo retained through disconnect/restart without PONG')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='sudagureum-outcomes-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, run in (('classic', classic), ('labeled', labeled), ('echo-evidence', echo_evidence),
                          ('rejected-retry', retry_after_rejection)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)


if __name__ == '__main__':
    main()
