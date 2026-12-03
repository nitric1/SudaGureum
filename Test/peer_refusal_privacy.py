"""Keep peer rejection details private while preserving failed outcomes and drafts."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import ssl
import subprocess
import tempfile
import uuid

from composer_commands import CommandIrc
from peer_conversations import BASE, dm, open_history, peer_record, result
from stage1_integration import certificate, check
from stage2_integration import ping
from stage3_auth import login, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD
from submission_wss import settled
from wss_client import Client


class RefusalIrc(CommandIrc):
    def __init__(self, mode):
        self.mode = mode
        self.marker = 'QA09 private trailing refusal ' + mode
        self.responses = []
        super().__init__(labels=mode != 'plain')

    def send(self, connection, data):
        if data.startswith(b':Collector!test@localhost PRIVMSG Peer :'):
            value = data.decode().partition(' PRIVMSG ')[2].rstrip('\r\n')
            label = self.message_labels.get(value, '')
            check(bool(label) == (self.mode != 'plain'), 'Fixture label negotiation differs from its mode')
            line = ':local 401 Collector Peer :' + self.marker + '\r\n'
            if self.mode == 'batch':
                response = (f'@label={label} :local BATCH +private-refusal labeled-response\r\n'
                            f'@batch=private-refusal {line}:local BATCH -private-refusal\r\n').encode()
            else:
                response = ((f'@label={label} ' if label else '') + line).encode()
            self.responses.append(response)
            return super().send(connection, response)
        return super().send(connection, data)


def verify_failure(client, server, conversation, identifier, payload):
    saved = settled(client, server, conversation, identifier, 'failed')
    history = open_history(client, server, conversation, 'rejection-' + identifier)
    rows = [row for row in history['entries'] if row.get('submission') == identifier]
    check(len(rows) == 1 and rows[0]['id'] == saved['archive_id'] and rows[0]['outcome'] == 'failed'
          and rows[0]['direction'] == 'outgoing' and rows[0]['text'] == saved['text'] == payload,
          'Private rejection changed or duplicated the written failed history row')


def run(executable, directory, certificates, mode, browser_channel):
    with closing(RefusalIrc(mode)) as irc:
        values = prepare(executable, directory, irc, certificates, '#send')
        with web_server(executable, directory, irc, values) as connection:
            dm(irc, connection, 'Peer', 'private recipient exists')
            with closing(Client(BASE, login(values), ssl._create_unverified_context())) as client:
                server = values['irc_server_name']
                peer = peer_record(client, server, 'Peer')['id']
                identifier = uuid.uuid4().hex
                payload = 'private refusal payload ' + mode
                result(client.send_submission(server, peer, identifier, payload))
                verify_failure(client, server, peer, identifier, payload)
                irc.send(connection, irc.responses[-1])
                ping(irc, connection, 'Collector', 'late-rejection-' + mode)
                verify_failure(client, server, peer, identifier, payload)
                if browser_channel:
                    body = 'browser private refusal ' + mode
                    env = dict(os.environ, SUDA_TEST_USER=values['user_id'], SUDA_TEST_PASSWORD=PASSWORD,
                               SUDA_TEST_PEER=peer, SUDA_TEST_TEXT=body)
                    browser = subprocess.run(['node', str(Path(__file__).with_suffix('.cjs')), browser_channel],
                                             capture_output=True, text=True, encoding='utf-8', env=env, timeout=35)
                    check(browser.returncode == 0, browser.stderr)
                    attempt = json.loads(browser.stdout)['id']
                    verify_failure(client, server, peer, attempt, body)
                expected = 2 if browser_channel else 1
                check(len(irc.wire_messages()) == expected, 'Refusal recovery replayed private chat')
                print('PASS: failed history/outcome and explicit browser draft recovery', mode, flush=True)
        outputs = [directory / 'last-output.txt'] + list(Path(values['log_path']).glob('*'))
        for path in outputs:
            if path.is_file():
                text = path.read_text(encoding='utf-8', errors='replace')
                check(irc.marker not in text, 'Private 401 trailing text appeared in ordinary log: ' + path.name)
                check('401' in text, 'Privacy check accidentally removed the diagnostic category')
    print('PASS: private rejection log redaction', mode, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--mode', action='append', choices=('plain', 'exact', 'batch'))
    parser.add_argument('--browser-channel')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-peer-refusal-') as temporary:
        root = Path(temporary)
        certificate(root, 'openssl')
        for mode in args.mode or ('plain', 'exact', 'batch'):
            directory = root / mode
            directory.mkdir()
            run(args.executable.resolve(), directory, root, mode, args.browser_channel)


if __name__ == '__main__':
    main()
