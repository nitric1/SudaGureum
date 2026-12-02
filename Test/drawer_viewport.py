"""Check real Chrome zoom and visual viewport focus against long fixture drawers."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from drawer_lifecycle import LifecycleIrc
from members_wss import names
from stage1_integration import certificate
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
            # Real private receipts populate the normal account catalog and native links.
            for i in range(65):
                irc.send(conn, f':Saved{i:03}!test@local PRIVMSG Collector :Saved private receipt {i}\r\n'.encode())
            ping(irc, conn, 'Collector', 'viewport-catalog')
            env = dict(os.environ, SUDA_TEST_USER=values['user_id'], SUDA_TEST_PASSWORD=PASSWORD,
                       SUDA_TEST_ARTIFACTS=os.environ.get('SUDA_TEST_ARTIFACTS', str(root / 'browser')))
            subprocess.run(['node', str(Path(__file__).with_suffix('.cjs')), args.browser_channel],
                           env=env, check=True, timeout=90)
    finally:
        irc.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-drawer-viewport-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        run(args, root)
