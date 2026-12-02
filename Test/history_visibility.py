"""Check actual log visibility through clipping ancestors and live browser overlays."""

import argparse
import json
import os
import shutil
from pathlib import Path
import subprocess
import tempfile

from stage1_integration import certificate, check
from stage1_send import Peer
from stage2_integration import ping
from stage3_auth import web_server
from stage3_browser import seeded_archive
from nickname_completion import CompletionIrc
from stage3_history import prepare
from stage3_setup import PASSWORD


def run(args, root):
    irc = CompletionIrc()
    try:
        values = prepare(args.executable.resolve(), root, irc, root, '#send')
        web = root / 'visibility-web'
        shutil.copytree(values['web_path'], web)
        with (web / 'static' / 'history.css').open('a', encoding='utf-8') as stylesheet:
            stylesheet.write(Path(__file__).with_suffix('.css').read_text(encoding='utf-8'))
        values['web_path'] = str(web)
        archive = Path(values['data_path']) / 'Archive.db'
        seeded_archive(archive, values)
        with web_server(args.executable.resolve(), root, irc, values) as conn:
            peer = Peer(irc, '#send')
            try:
                env = dict(os.environ, SUDA_TEST_USER=values['user_id'], SUDA_TEST_PASSWORD=PASSWORD,
                           SUDA_TEST_ARTIFACTS=os.environ.get('SUDA_TEST_ARTIFACTS', str(root / 'browser')))
                with subprocess.Popen(['node', str(Path(__file__).with_suffix('.cjs')), args.browser_channel],
                                      env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      text=True, encoding='utf-8') as process:
                    try:
                        for line in process.stdout:
                            command, *arguments = json.loads(line)
                            result = None
                            if command == 'messages':
                                for message in arguments:
                                    peer.send(message)
                                ping(irc, conn, 'Collector', 'read-visibility-messages')
                            else:
                                raise AssertionError(command)
                            process.stdin.write(json.dumps(result) + '\n')
                            process.stdin.flush()
                        check(process.wait(timeout=10) == 0, 'history visibility browser cases failed')
                    finally:
                        if process.poll() is None:
                            process.kill()
            finally:
                peer.close()
    finally:
        irc.close()
    print('PASS: ancestor clipping, completion and Actions read visibility')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-history-visibility-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        run(args, root)
