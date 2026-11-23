"""Verify own-message echo reconciliation without losing intentional or peer messages."""

import argparse
from contextlib import closing
from pathlib import Path
import socket
import sqlite3
import tempfile
import time

from stage1_integration import check
from stage2_integration import eventually, ping, rows
from stage3_auth import certificate, login, web_server
from stage3_history import history, prepare
from stage1_send import Peer, SendingIrc, completed, csrf, submit


def echo(irc, conn, nickname, text, suffix='!test@localhost'):
    irc.send(conn, f':{nickname}{suffix} PRIVMSG #send :{text}\r\n'.encode())
    ping(irc, conn, irc.names[conn], 'after-echo-' + str(time.monotonic_ns()))


def tracked(archive):
    with closing(sqlite3.connect(archive)) as db:
        return db.execute('SELECT attempt,sendOrder FROM OutgoingEcho ORDER BY sendOrder').fetchall()


def immediate_case(executable, directory, certificates):
    irc = SendingIrc(echo=True)
    values = prepare(executable, directory, irc, certificates, '#send')
    archive = Path(values['data_path']) / 'Archive.db'
    peer = None
    try:
        with web_server(executable, directory, irc, values) as conn:
            peer = Peer(irc, '#send')
            cookie = login(values)
            token = csrf(cookie)
            expected = []
            for index in range(12):
                text = f'A{index}: browser'
                _, _, identifier = submit(cookie, token, text)
                completed(cookie, identifier)
                eventually(lambda: any(line.endswith(' :' + text) for line in peer.transcript), 'Peer missed browser send')
                peer.send(f'B{index}: reply')
                expected.extend([('Collector', text), ('Peer', f'B{index}: reply')])
            eventually(lambda: len(rows(archive)) >= len(expected), 'A/B exchange missing')
            ping(irc, conn, 'Collector', 'all-echoes-processed')
            history(cookie, expected)
            check(len(rows(archive)) == len(expected), 'Immediate echoes duplicated outgoing rows')
            check(not tracked(archive), 'An immediate echo was not consumed')
            snapshot = rows(archive)
        check(not tracked(archive), 'Disconnected attempt retained obsolete echo candidates')
        with web_server(executable, directory, irc, values):
            history(login(values), expected)
            check(rows(archive) == snapshot, 'Restart changed reconciled history')
    finally:
        if peer:
            peer.close()
        irc.close()
    print('PASS: echo-enabled A/B exchanges, independent peer transcript, single ordered history rows, refresh/restart')


def delayed_case(executable, directory, certificates):
    irc = SendingIrc()
    values = prepare(executable, directory, irc, certificates, '#send')
    archive = Path(values['data_path']) / 'Archive.db'
    peer = None
    try:
        with web_server(executable, directory, irc, values) as conn:
            peer = Peer(irc, '#send')
            cookie = login(values)
            token = csrf(cookie)
            expected = []
            identifiers = []
            for text in ('without echo', 'later echo', 'identical', 'identical'):
                _, _, identifier = submit(cookie, token, text)
                completed(cookie, identifier)
                expected.append(('Collector', text))
                identifiers.append(identifier)
            peer.send('identical')
            expected.append(('Peer', 'identical'))
            eventually(lambda: len(rows(archive)) == len(expected), 'Identical peer message was suppressed')
            # Echo a later distinct send while an earlier send has no echo.
            echo(irc, conn, 'Collector', 'later echo', suffix='')
            check(len(rows(archive)) == len(expected), 'An older no-echo send blocked the later echo')
            time.sleep(1.1)
            for text in ('without echo', 'identical', 'identical'):
                echo(irc, conn, 'Collector', text)
            check(len(rows(archive)) == len(expected), 'Late/identical echoes added extra history rows')
            check(not tracked(archive), 'Echo multiplicity/order was not consumed')
            _, _, before_nick = submit(cookie, token, 'across nickname')
            completed(cookie, before_nick)
            expected.append(('Collector', 'across nickname'))
            irc.rename(conn, 'Renamed')
            ping(irc, conn, 'Renamed', 'renamed-before-echo')
            echo(irc, conn, 'Renamed', 'across nickname', '!changed@cloak')
            _, _, after_nick = submit(cookie, token, 'after nickname')
            completed(cookie, after_nick)
            expected.append(('Renamed', 'after nickname'))
            # A different user can take the old nickname and send identical text.
            echo(irc, conn, 'Collector', 'after nickname', '!someone@elsewhere')
            expected.append(('Collector', 'after nickname'))
            echo(irc, conn, 'Renamed', 'after nickname', '!new@cloak')
            history(cookie, expected)
            check(len(rows(archive)) == len(expected), 'Nickname/host change lost or duplicated a message')
            baseline = irc.wire_messages()
            with closing(sqlite3.connect(archive)) as db:
                db.execute("CREATE TRIGGER block_echo_prepare BEFORE INSERT ON OutgoingEcho BEGIN SELECT RAISE(FAIL, 'injected'); END")
                db.commit()
            _, _, blocked = submit(cookie, token, 'blocked before dispatch')
            completed(cookie, blocked, 'failed')
            check(irc.wire_messages() == baseline, 'Untracked submission reached the wire')
            with closing(sqlite3.connect(archive)) as db:
                db.execute('DROP TRIGGER block_echo_prepare')
                db.commit()
            _, _, old_attempt = submit(cookie, token, 'same after reconnect')
            completed(cookie, old_attempt)
            expected.append(('Renamed', 'same after reconnect'))
            previous_scope = tracked(archive)[-1][0]
            irc.send(conn, b'ERROR :reconnect now\r\n')
            eventually(lambda: len(irc.connections) >= 3, 'IRC did not reconnect')  # collector, peer, collector
            replacement = irc.connections[-1]
            eventually(lambda: irc.names.get(replacement) == 'Collector', 'Replacement did not register')
            ping(irc, replacement, 'Collector', 'replacement-joined')
            check(not tracked(archive), 'Previous connection candidates survived reconnect')
            # Old association cannot consume an ordinary current own message.
            echo(irc, replacement, 'Collector', 'same after reconnect')
            expected.append(('Collector', 'same after reconnect'))
            _, _, new_attempt = submit(cookie, token, 'same after reconnect')
            completed(cookie, new_attempt)
            expected.append(('Collector', 'same after reconnect'))
            check(tracked(archive)[-1][0] != previous_scope, 'Reconnect reused the echo scope')
            echo(irc, replacement, 'Collector', 'same after reconnect')
            history(cookie, expected)
            check(len(rows(archive)) == len(expected), 'Old scope claimed a new submission')
    finally:
        if peer:
            peer.close()
        irc.close()
    print('PASS: mixed no-echo/late echoes, identical intentional sends and peer text, nickname/host changes,')
    print('      reused old nickname, reconnect scope isolation, consumed multiplicity and ordered history')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(('127.0.0.1', 44444)) != 0, 'Port 44444 must be unused')
    with tempfile.TemporaryDirectory(prefix='sudagureum-echo-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, run in (('immediate', immediate_case), ('delayed', delayed_case)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)


if __name__ == '__main__':
    main()
