"""Preserve ordinary private messages when credentials occur only in omitted metadata."""

import argparse
from contextlib import closing
from pathlib import Path
import ssl
import tempfile

from archive_schema import current_archive_schema
from composer_commands import CommandIrc
from fixture_sql import connect_archive, seed_config
from peer_conversations import BASE, current_catalog, open_history
from stage1_integration import certificate, check
from stage2_integration import ping
from stage3_auth import login, web_server
from stage3_history import prepare
from wss_client import Client


class CredentialIrc(CommandIrc):
    def send(self, connection, data):
        super().send(connection, data)
        if data.startswith(b':Collector!test@localhost PRIVMSG NickServ :IDENTIFY '):
            super().send(connection, b':NickServ!service@localhost NOTICE Collector :You are now identified for Collector.\r\n')


def run(executable, directory, certificates, nickserv):
    with closing(CredentialIrc()) as irc:
        values = prepare(executable, directory, irc, certificates, '#send')
        with closing(connect_archive(Path(values['data_path']) / 'Archive.db')) as db:
            db.executescript(current_archive_schema())
            seed_config(db, values)
            column = 'nickServPassword' if nickserv else 'serverPassword'
            db.execute('UPDATE ServerProfile SET ' + column + '=?', ('cat',))
            db.commit()
        with web_server(executable, directory, irc, values) as connection:
            irc.send(connection, b':Bob!cathy@localhost PRIVMSG Collector :hello\r\n'
                                b':Bob!peer@cat.host PRIVMSG Collector :hello\r\n'
                                b'@cat-key=value :Bob!peer@localhost PRIVMSG Collector :hello\r\n'
                                b'@opaque=cat :Bob!peer@localhost PRIVMSG Collector :hello\r\n'
                                b':Bob!peer@localhost PRIVMSG Collector :reflected cat\r\n'
                                b':cat!peer@localhost PRIVMSG Collector :hello\r\n')
            ping(irc, connection, 'Collector', 'private-credential-projection')
            with closing(Client(BASE, login(values), ssl._create_unverified_context())) as client:
                server = current_catalog(client)[0]
                peers = [row for row in server['conversations'] if row['kind'] == 'peer']
                check(len(peers) == 1 and peers[0]['target'] == 'Bob', peers)
                messages = open_history(client, server['key'], peers[0]['id'], 'credential-fields')['entries']
                check(len(messages) == 4 and all(row['sender'] == 'Bob' and row['text'] == 'hello' for row in messages),
                      'Omitted metadata suppressed or contaminated ordinary private history')
        output = ''.join(path.read_text(encoding='utf-8', errors='replace')
                         for path in Path(values['log_path']).glob('*') if path.is_file())
        for marker in ('cathy', 'cat.host', 'cat-key', 'opaque=cat', 'reflected cat'):
            check(marker not in output, 'Private metadata or credential appeared in ordinary logs')
    print('PASS: private credential projection', 'NickServ' if nickserv else 'server', 'metadata retained as four ordinary rows')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-peer-credentials-') as temporary:
        root = Path(temporary)
        certificate(root, 'openssl')
        for nickserv in (False, True):
            directory = root / ('nickserv' if nickserv else 'server')
            directory.mkdir()
            run(args.executable.resolve(), directory, root, nickserv)


if __name__ == '__main__':
    main()
