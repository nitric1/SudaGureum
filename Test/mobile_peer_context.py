"""Distinguish same-nickname private histories on two real local IRC networks."""
import argparse
from contextlib import closing, ExitStack
import json
import os
from pathlib import Path
import ssl
import subprocess
import tempfile

from fixture_sql import connect_archive
from multiple_servers import Network
from peer_conversations import dm, current_catalog
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually
from stage3_auth import login, request, web_server
from stage3_history import prepare
from wss_client import Client


def run(args, root):
    with ExitStack() as stack:
        north = stack.enter_context(closing(Network()))
        south = stack.enter_context(closing(Network()))
        values = prepare(args.executable.resolve(), root, north, root, '#send')
        labels = ['North', 'South network with a long display label for private conversations']
        values['irc_server_name'] = labels[0]
        with web_server(args.executable.resolve(), root, north, values) as north_connection:
            cookie = login(values)
            token = csrf(cookie)
            status, headers, body = request('POST', '/server/add', dict(display_name=labels[1],
                host='127.0.0.1', port=str(south.port), nickname='Collector', csrf=token), cookie)
            check(status == 303 and headers.get('Location') == '/servers', (status, body))
            with closing(connect_archive(Path(values['data_path']) / 'Archive.db')) as db:
                other = db.execute('SELECT serverName FROM ServerProfile WHERE originalProfile=0').fetchone()[0]
            checked_control(cookie, token, other, 'connect')
            south.wait_registered('Collector')
            markers = ['Private receipt from North', 'Private receipt from South']
            dm(north, north_connection, 'SameNick', markers[0])
            dm(south, south.connections[0], 'SameNick', markers[1])
            with closing(Client('https://localhost:44444', cookie, ssl._create_unverified_context())) as client:
                def peers():
                    return [(server, row) for server in current_catalog(client)
                            for row in server['conversations'] if row['kind'] == 'peer' and row['target'] == 'SameNick']
                eventually(lambda: len(peers()) == 2, 'Both private histories must be saved')
                rows = peers()
            cases = []
            for server, label, marker in zip([values['irc_server_name'], other], labels, markers):
                record = next(row for profile, row in rows if profile['key'] == server)
                cases.append(dict(conversation=record['id'], server=server, label=label, marker=marker))
            check(cases[0]['conversation'] != cases[1]['conversation'], 'Private identities crossed servers')
            env = dict(os.environ, SUDA_TEST_COOKIE=cookie, SUDA_DM_CASES=json.dumps(cases),
                       SUDA_TEST_ARTIFACTS=os.environ.get('SUDA_TEST_ARTIFACTS', str(root / 'screenshots')))
            subprocess.run(['node', str(Path(__file__).with_suffix('.cjs')), args.browser_channel],
                           env=env, check=True, timeout=45)
    print('PASS: two same-nickname DMs identify their real server inline at 280/390px')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-mobile-peer-context-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        run(args, root)
