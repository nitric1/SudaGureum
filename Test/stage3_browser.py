"""Exercise live history in Chromium with an independent IRC peer and temporary archives."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import shutil
import socket
import sqlite3
import subprocess
import tempfile
import time
import uuid

from fixture_sql import connect_archive, seed_config, seed_gap, seed_logs, seed_submission
from archive_schema import current_archive_schema
from stage1_integration import check
from stage1_send import Peer, SendingIrc
from stage2_integration import eventually
from stage3_auth import certificate, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


class BrowserIrc(SendingIrc):
    allow_moderated = False

    def send(self, conn, data):
        if not self.allow_moderated and data.startswith(b':Collector!test@localhost PRIVMSG #send :moderated reply\r\n'):
            if self.names.get(conn) == 'Peer':
                super().send(self.collector(), b':local 404 Collector #send :Channel is moderated\r\n')
            return
        super().send(conn, data)

    def collector(self):
        return next(conn for conn in reversed(self.connections) if self.names.get(conn) == 'Collector')


def seeded_archive(archive, values):
    # Seed sparse IDs and one closed gap in the compatible archive.
    key = (values['user_id'], values['irc_server_name'], values['irc_channel'])
    stamp = int(time.time()) - 3600
    first = 2**53 + 1
    archive.parent.mkdir(exist_ok=True)
    with closing(connect_archive(archive)) as db:
        db.executescript(current_archive_schema())
        seed_config(db, values)
        seed_logs(db, ((first + 3 * i, key[0], key[1], key[2], stamp, 'Reader', 5, f'prior {i:03}', 1, 0) for i in range(225)))
        seed_gap(db, key[0], key[1], key[2], first + 42, stamp, stamp + 20, 0, 0, None)
        db.commit()


def browser(mode, irc, peer, values, archive, channel, heading_color):
    script = Path(__file__).with_suffix('.cjs')
    env = dict(os.environ, SUDA_TEST_USER=values['user_id'], SUDA_TEST_PASSWORD=PASSWORD)
    with subprocess.Popen(['node', str(script), mode, channel, heading_color], text=True, encoding='utf-8', env=env,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        next_control = len(getattr(irc, 'controls', ()))
        try:
            for line in process.stdout:
                command, *args = json.loads(line)
                result = None
                if command == 'messages':
                    for message in args:
                        peer.send(message)
                    with closing(connect_archive(archive)) as db:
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
                elif command == 'allow-moderated':
                    irc.allow_moderated = True
                elif command == 'save-refused-attempt':
                    result = uuid.uuid4().hex
                    with closing(connect_archive(archive)) as db:
                        seed_submission(db, values['user_id'], values['irc_server_name'], values['irc_channel'],
                                        result, args[0], 2, args[1])
                        db.commit()
                elif command == 'irc':
                    from stage2_integration import ping
                    irc.send(irc.collector(), ('\r\n'.join(args) + '\r\n').encode())
                    ping(irc, irc.collector(), 'Collector', 'browser-roster-' + uuid.uuid4().hex)
                elif command == 'names':
                    from members_wss import names
                    names(irc, irc.collector(), '#send', args[0], end=args[1] if len(args) > 1 else True)
                elif command == 'checkpoint':
                    result = sum(record.connection is irc.collector() and record.command in
                                 {'NICK', 'AWAY', 'TOPIC', 'MODE', 'INVITE', 'KICK', 'PRIVMSG', 'WHOIS'}
                                 for record in irc.commands)
                elif command == 'expect-control':
                    record = irc.wait_control(next_control)
                    _, _, raw = record.raw.partition(' ')
                    check((raw if record.label else record.raw) == args[0], (record.raw, args[0]))
                    result = next_control
                    next_control += 1
                elif command == 'confirm-control':
                    irc.confirm(irc.controls[args[0]], batch=irc.labels)
                elif command == 'refuse-control':
                    irc.refuse(irc.controls[args[0]], args[1])
                elif command == 'assert-no-actions':
                    from stage2_integration import ping
                    ping(irc, irc.collector(), 'Collector', 'no-action-fence')
                    actual = sum(record.connection is irc.collector() and record.command in
                                 {'NICK', 'AWAY', 'TOPIC', 'MODE', 'INVITE', 'KICK', 'PRIVMSG', 'WHOIS'}
                                 for record in irc.commands)
                    check(actual == args[0], ('Unexpected action frame', actual, args[0]))
                elif command == 'fence':
                    from stage2_integration import ping
                    ping(irc, irc.collector(), 'Collector', 'action-fence')
                else:
                    raise AssertionError(command)
                process.stdin.write(json.dumps(result) + '\n')
                process.stdin.flush()
            check(process.wait(timeout=10) == 0, f'Browser case {mode} failed')
        finally:
            if process.poll() is None:
                process.kill()


def run(args, directory, certificates, seeded):
    from channel_controls_peer import ControlledChannelIrc
    irc = ControlledChannelIrc(labels=args.action_labels) if args.channel_actions_only else BrowserIrc(echo=seeded)
    try:
        executable = args.executable.resolve()
        values = prepare(executable, directory, irc, certificates, '#send')
        web_root = directory / 'browser-web'
        shutil.copytree(values['web_path'], web_root)
        values['web_path'] = str(web_root)
        original_css = (web_root / 'static' / 'history.css').read_bytes()
        original_login = (web_root / 'templates' / 'login.mustache').read_text(encoding='utf-8')
        archive = Path(values['data_path']) / 'Archive.db'
        if seeded:
            seeded_archive(archive, values)
        modes = tuple('actions-' + action for action in (args.action or ('topic', 'role', 'invite', 'kick', 'composer', 'stale'))) if args.channel_actions_only else ('roster',) if args.roster_only else (('seeded', 'reopened', 'switched') if seeded else ('empty', 'reopened', 'roster'))
        for mode in modes:
            working_directory = directory / ('working-' + mode)
            working_directory.mkdir()
            if mode == 'switched':
                # Leave the first root intact so only the configuration selects the new heading.
                second_root = directory / 'second-web'
                shutil.copytree(web_root, second_root)
                values['web_path'] = str(second_root)
            selected_root = Path(values['web_path'])
            heading_color = 'rgb(15, 47, 79)' if mode in ('empty', 'seeded') else 'rgb(31, 63, 95)'
            if mode != 'switched':
                stylesheet = selected_root / 'static' / 'history.css'
                stylesheet.write_bytes(original_css + f'\nh1 {{ color: {heading_color}; }}\n'.encode('ascii'))
            login_template = selected_root / 'templates' / 'login.mustache'
            login_template.write_text(original_login.replace('<h2>Sign in</h2>', f'<h2>Sign in ({mode})</h2>'),
                                      encoding='utf-8')
            with web_server(executable, working_directory, irc, values, config_directory=directory):
                peer = Peer(irc, '#send')
                try:
                    browser(mode, irc, peer, values, archive, args.browser_channel, heading_color)
                finally:
                    peer.close()
    finally:
        irc.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    parser.add_argument('--roster-only', action='store_true', help='Run the live roster Chrome acceptance only')
    parser.add_argument('--channel-actions-only', action='store_true')
    parser.add_argument('--action', action='append', choices=['topic', 'role', 'invite', 'kick', 'composer', 'stale'])
    parser.add_argument('--action-labels', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-live-browser-') as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        for seeded in ((False,) if args.roster_only or args.channel_actions_only else (False, True)):
            directory = root / ('seeded' if seeded else 'empty')
            directory.mkdir()
            run(args, directory, root, seeded)
