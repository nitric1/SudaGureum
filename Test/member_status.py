"""Expose real initial roster waits and service errors without exposing stale actions."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

from drawer_lifecycle import LifecycleIrc
from members_wss import names
from stage1_integration import certificate, check
from stage2_integration import ping
from stage3_auth import web_server
from stage3_browser import seeded_archive
from stage3_history import prepare
from stage3_setup import PASSWORD


def run(args, root):
    irc = LifecycleIrc()
    try:
        values = prepare(args.executable.resolve(), root, irc, root, '#send')
        seeded_archive(Path(values['data_path']) / 'Archive.db', values)
        with web_server(args.executable.resolve(), root, irc, values) as conn:
            irc.wait('Collector', 'NAMES :#send')
            names(irc, conn, '#send', irc.members)
            irc.send(conn, b':SavedPeer!test@local PRIVMSG Collector :Private history receipt\r\n')
            ping(irc, conn, 'Collector', 'status-private')
            env = dict(os.environ, SUDA_TEST_USER=values['user_id'], SUDA_TEST_PASSWORD=PASSWORD,
                       SUDA_TEST_ARTIFACTS=os.environ.get('SUDA_TEST_ARTIFACTS', str(root / 'browser')))
            with subprocess.Popen(['node', str(Path(__file__).with_suffix('.cjs')), args.browser_channel],
                                  env=env, text=True, encoding='utf8', stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
                try:
                    for line in process.stdout:
                        command, *arguments = json.loads(line)
                        result = irc.command(conn, command, arguments)
                        process.stdin.write(json.dumps(result) + '\n')
                        process.stdin.flush()
                    check(process.wait(timeout=10) == 0, 'Member status browser cases failed')
                finally:
                    if process.poll() is None:
                        process.kill()
    finally:
        irc.close()
    print('PASS: actual first roster delay/error/unavailable and fresh recovery on desktop/mobile, single status, healthy layout, /names and DM guidance')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-member-status-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        run(args, root)
