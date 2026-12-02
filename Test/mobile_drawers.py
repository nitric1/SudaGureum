"""Exercise workspace drawers in installed Chrome against an unchanged fixture service."""

import argparse
import json
import os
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


def run(args, root, *, channel='#send', topic=None, script=None):
    irc = CompletionIrc()
    try:
        if topic is not None:
            irc.topics[channel.lower()] = topic
        values = prepare(args.executable.resolve(), root, irc, root, channel)
        archive = Path(values['data_path']) / 'Archive.db'
        seeded_archive(archive, values)
        with web_server(args.executable.resolve(), root, irc, values) as conn:
            peer = Peer(irc, channel)
            try:
                env = dict(os.environ, SUDA_TEST_USER=values['user_id'], SUDA_TEST_PASSWORD=PASSWORD,
                           SUDA_TEST_ARTIFACTS=os.environ.get('SUDA_TEST_ARTIFACTS', str(root / 'browser')),
                           SUDA_TEST_CHANNEL=channel, SUDA_TEST_TOPIC=topic or '')
                with subprocess.Popen(['node', str(script or Path(__file__).with_suffix('.cjs')), args.browser_channel],
                                      env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      text=True, encoding='utf-8') as process:
                    try:
                        for line in process.stdout:
                            command, *arguments = json.loads(line)
                            result = None
                            if command == 'messages':
                                for message in arguments:
                                    peer.send(message)
                                ping(irc, conn, 'Collector', 'mobile-messages')
                            elif command == 'part-confirm':
                                irc.wait('Collector', 'PART #send :Leaving')
                                irc.send(conn, b':Collector!test@localhost PART #send :leaving\r\n')
                                ping(irc, conn, 'Collector', 'mobile-part')
                            else:
                                raise AssertionError(command)
                            process.stdin.write(json.dumps(result) + '\n')
                            process.stdin.flush()
                        check(process.wait(timeout=10) == 0, 'Mobile drawer browser cases failed')
                    finally:
                        if process.poll() is None:
                            process.kill()
            finally:
                peer.close()
    finally:
        irc.close()
    print('PASS: mobile drawer focus, dismissal, resize, stale roster, covered reads and completion')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-mobile-drawers-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        run(args, root)
