"""Check retained roster refresh, long-drawer focus and nested dismissal in Chrome."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import subprocess
import tempfile

from members_wss import names
from stage1_integration import certificate, check
from stage1_send import SendingIrc
from stage2_integration import eventually, ping
from stage3_auth import web_server
from stage3_browser import seeded_archive
from stage3_history import prepare
from stage3_setup import PASSWORD


def wire_command(line):
    if line.startswith('@'):
        _, _, line = line.partition(' ')
    return line.lstrip().partition(' ')[0].upper()


class LifecycleIrc(SendingIrc):
    def __init__(self):
        self.members = ['Collector', 'Alpha', 'Alpine'] + [f'Person{i:03}' for i in range(160)]
        self.mapping = 'ascii'
        self.whois = 0
        super().__init__()

    def confirm(self, conn, channel):
        super().confirm(conn, channel)
        if self.names[conn] == 'Collector':
            self.send(conn, f':local 005 Collector CASEMAPPING={self.mapping} PREFIX=(ov)@+ :supported\r\n'.encode())
            for offset in range(0, len(self.members), 20):
                chunk = ' '.join(self.members[offset:offset + 20])
                self.send(conn, f':local 353 Collector = {channel} :{chunk}\r\n'.encode())
            self.send(conn, f':local 366 Collector {channel} :End\r\n'.encode())

    def command(self, conn, name, arguments):
        if name == 'wire-counts':
            with self.changed:
                counts = Counter(wire_command(line) for nick, line in self.frames if nick == 'Collector')
            return {operation: counts[operation] for operation in ('NAMES', 'PRIVMSG')}
        if name == 'message':
            self.send(conn, f':Alpha!test@local PRIVMSG #send :{arguments[0]}\r\n'.encode())
        elif name == 'join':
            nickname = arguments[0]
            self.members.append(nickname)
            self.send(conn, f':{nickname}!test@local JOIN :#send\r\n'.encode())
        elif name == 'capability':
            self.mapping = 'rfc1459' if self.mapping == 'ascii' else 'ascii'
            self.send(conn, f':local 005 Collector CASEMAPPING={self.mapping} :supported\r\n'.encode())
        elif name == 'lose':
            self.hold_join = True
            self.send(conn, b':Collector!test@localhost PART #send :fixture departure\r\n')
        elif name == 'rejoin':
            self.hold_join = False
            self.confirm(conn, '#send')
        elif name == 'long-whois':
            def queries():
                return [line for nick, line in self.frames if nick == 'Collector' and line.startswith('WHOIS ')]
            eventually(lambda: len(queries()) > self.whois, 'WHOIS did not reach IRC')
            line = queries()[self.whois]
            self.whois += 1
            nickname = line.partition(' ')[2].lstrip(':')
            check(nickname == 'Alpha', line)
            real = 'Detailed field notes ' * 15
            away = 'Away from the telescope ' * 14
            self.send(conn, (f':local 311 Collector Alpha alpha observer.local * :{real}\r\n'
                             ':local 312 Collector Alpha local :Fixture server\r\n'
                             ':local 330 Collector Alpha account :Logged in\r\n'
                             f':local 301 Collector Alpha :{away}\r\n'
                             ':local 318 Collector Alpha :End\r\n').encode())
        else:
            raise AssertionError(name)
        ping(self, conn, 'Collector', 'drawer-' + name)


def run(args, root):
    irc = LifecycleIrc()
    try:
        values = prepare(args.executable.resolve(), root, irc, root, '#send')
        seeded_archive(Path(values['data_path']) / 'Archive.db', values)
        with web_server(args.executable.resolve(), root, irc, values) as conn:
            # The initial PREFIX declaration causes a real roster resynchronization.
            irc.wait('Collector', 'NAMES :#send')
            names(irc, conn, '#send', irc.members)
            env = dict(os.environ, SUDA_TEST_USER=values['user_id'], SUDA_TEST_PASSWORD=PASSWORD,
                       SUDA_TEST_ARTIFACTS=os.environ.get('SUDA_TEST_ARTIFACTS', str(root / 'browser')))
            with subprocess.Popen(['node', str(Path(__file__).with_suffix('.cjs')), args.browser_channel],
                                  env=env, text=True, encoding='utf-8',
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
                try:
                    for line in process.stdout:
                        name, *arguments = json.loads(line)
                        result = irc.command(conn, name, arguments)
                        process.stdin.write(json.dumps(result) + '\n')
                        process.stdin.flush()
                    check(process.wait(timeout=10) == 0, 'Drawer lifecycle browser cases failed')
                finally:
                    if process.poll() is None:
                        process.kill()
    finally:
        irc.close()
    print('PASS: real retained JOIN refresh, stale actions, long-drawer Tab/Shift+Tab, nested Escape, WHOIS, scope loss, WSS outages, session revocation, /names recovery and covered-log reads')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-drawer-lifecycle-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        run(args, root)
