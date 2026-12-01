"""Exercise startup recipient replies and authentication provenance over controlled IRC."""
import argparse
from contextlib import closing
from pathlib import Path
import ssl
import tempfile
import uuid

from archive_schema import current_archive_schema
from composer_commands import CommandIrc
from fixture_sql import connect_archive, seed_config
from peer_conversations import BASE, current_catalog, dm, open_history, peer_record, result
from stage1_integration import certificate, check
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare
from wss_client import Client



class StartupIrc(CommandIrc):
    def __init__(self, labels):
        self.batched = False
        self.ambiguous_reply = False
        self.last_echo = None
        super().__init__(labels=labels)

    def send(self, conn, data):
        prefix = b':Collector!test@localhost PRIVMSG Peer :'
        if data.startswith(prefix):
            if self.ambiguous_reply:
                return super().send(conn, b':local 401 Collector Peer :Unassigned startup or runtime refusal\r\n')
            value = data.decode().split(' PRIVMSG ', 1)[1].rstrip('\r\n')
            label = self.message_labels.get(value)
            if label:
                self.last_echo = ((f'@label={label} :local BATCH +startup-runtime labeled-response\r\n'
                                   f'@batch=startup-runtime {data.decode()}:local BATCH -startup-runtime\r\n').encode()
                                  if self.batched else f'@label={label} '.encode() + data)
                return super().send(conn, self.last_echo)
        return super().send(conn, data)


def settled(client, server, conversation, identifier, expected):
    found = []
    def done():
        record = result(client.get_submission(server, conversation, identifier))
        if record['state'] != 'pending' and not record['feedback_pending']:
            found.append(record)
            return True
        return False
    eventually(done, 'Startup-recipient send did not settle')
    check(found[-1]['state'] == expected, found[-1])
    return found[-1]


def count_writes(irc):
    return sum(line == 'PRIVMSG Peer :hello' for _, line in irc.wire_messages())


def run_case(executable, directory, certificates, labels):
    with closing(StartupIrc(labels)) as irc:
        values = prepare(executable, directory, irc, certificates, '#send')
        archive = Path(values['data_path']) / 'Archive.db'
        with closing(connect_archive(archive)) as db:
            db.executescript(current_archive_schema())
            seed_config(db, values)
            db.execute('UPDATE ServerProfile SET startupCommands=?',
                       ('PRIVMSG Peer :hello\nPRIVMSG AuthBot,SecondAuth :LOGIN account cat',))
            db.commit()
        saved_peer = None
        # The same startup configuration runs again on restart; a reply must still write.
        for restart in range(2):
            with web_server(executable, directory, irc, values) as connection:
                dm(irc, connection, 'AuthBot', 'You are now logged in')
                dm(irc, connection, 'SecondAuth', 'password cat accepted')
                dm(irc, connection, 'Unrelated', 'back from vacation')
                dm(irc, connection, 'Peer', 'normal startup-recipient DM')
                cookie = login(values)
                with closing(Client(BASE, cookie, ssl._create_unverified_context())) as client:
                    server = values['irc_server_name']
                    peers = {row['target']: row for s in current_catalog(client) for row in s['conversations'] if row['kind'] == 'peer'}
                    check(set(peers) == {'Peer', 'Unrelated'}, peers)
                    conversation = peer_record(client, server, 'Peer')['id']
                    check(saved_peer is None or saved_peer == conversation, 'Saved startup peer identity changed')
                    saved_peer = conversation
                    unrelated = open_history(client, server, peers['Unrelated']['id'], 'unrelated')
                    check(any(row['text'] == 'back from vacation' for row in unrelated['entries']), 'Credential substring swallowed unrelated DM')
                    open_history(client, server, conversation, 'runtime-startup-peer')
                    for batched in ([False, True] if labels else [False]):
                        irc.batched = batched
                        before = count_writes(irc)
                        identifier = uuid.uuid4().hex
                        result(client.send_submission(server, conversation, identifier, 'hello'))
                        saved = settled(client, server, conversation, identifier, 'sent')
                        check(saved['archive_id'], saved)
                        ping(irc, connection, 'Collector', 'startup-runtime-written-' + identifier)
                        check(count_writes(irc) == before + 1, 'Runtime reply was blocked or replayed')
                        if labels:
                            check(irc.last_echo is not None, 'No runtime label echo produced')
                            irc.send(connection, irc.last_echo)
                            ping(irc, connection, 'Collector', 'startup-runtime-replayed-' + identifier)
                        page = open_history(client, server, conversation, 'verify-' + identifier)
                        check(sum(row.get('submission') == identifier for row in page['entries']) == 1,
                              'Equal startup/runtime body lost or duplicated its reserved row')
                    if not labels:
                        irc.ambiguous_reply = True
                        identifier = uuid.uuid4().hex
                        before = count_writes(irc)
                        result(client.send_submission(server, conversation, identifier, 'hello'))
                        saved = settled(client, server, conversation, identifier, 'unknown')
                        check(count_writes(irc) == before + 1, 'Ambiguous runtime reply was blocked or repeated')
                        page = open_history(client, server, conversation, 'uncertain-' + identifier)
                        rows = [row for row in page['entries'] if row.get('submission') == identifier]
                        check(len(rows) == 1 and rows[0]['id'] == saved['archive_id'] and rows[0]['outcome'] == 'unknown',
                              'Written uncertainty did not retain one truthful outgoing history row')
                        for _ in range(2):
                            result(client.get_submission(server, conversation, identifier))
                        ping(irc, connection, 'Collector', 'startup-uncertain-no-replay')
                        check(count_writes(irc) == before + 1, 'Unknown lookup replayed a startup-recipient reply')
                        irc.ambiguous_reply = False
        logs = ''.join(p.read_text(encoding='utf-8', errors='replace') for p in Path(values['log_path']).glob('*') if p.is_file())
        for marker in ('LOGIN account cat', 'You are now logged in', 'password cat accepted', 'back from vacation'):
            check(marker not in logs, 'Private/authentication content entered ordinary logs')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    args = parser.parse_args()
    executable = args.executable.resolve()
    with tempfile.TemporaryDirectory(prefix='sudagureum-startup-peer-') as temporary:
        root = Path(temporary)
        certificate(root, 'openssl')
        for labels in (False, True):
            directory = root / ('labeled' if labels else 'plain')
            directory.mkdir()
            run_case(executable, directory, root, labels)
            print('PASS: startup recipient runtime replies and authentication provenance', labels)


if __name__ == '__main__':
    main()
