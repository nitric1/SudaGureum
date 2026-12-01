"""Verify peer-send feedback ownership against active and retired public actions."""

import argparse
from contextlib import closing
from pathlib import Path
import ssl
import tempfile
import uuid

from members_wss import names, select
from stage1_integration import certificate, check
from stage2_integration import eventually, ping
from stage2_outcomes import FeedbackIrc
from stage3_auth import login, web_server
from stage3_history import prepare
from submission_wss import catalog, settled
from whois_wss import target
from wss_client import Client


def saved_peer(client, server, nickname):
    snapshot = client.command('catalog.list')['data']['servers']
    profile = next(row for row in snapshot if row['key'] == server)
    return next(row['id'] for row in profile['conversations']
                if row['kind'] == 'peer' and row['target'] == nickname)


def send(client, server, peer, text):
    identifier = uuid.uuid4().hex
    reply = client.command('submission.send', server=server, conversation=peer, id=identifier, text=text)
    check(reply['type'] == 'result', reply)
    return identifier


def run(executable, directory, certificates, operation):
    with closing(FeedbackIrc()) as irc:
        values = prepare(executable, directory, irc, certificates, '#send')
        with web_server(executable, directory, irc, values) as connection:
            irc.send(connection, b':FirstPeer!p@local PRIVMSG Collector :initial private receipt\r\n'
                                b':OtherPeer!p@local PRIVMSG Collector :other private receipt\r\n')
            ping(irc, connection, 'Collector', 'private-receipts')
            with closing(Client('https://localhost:44444', login(values), ssl._create_unverified_context())) as client:
                server, channel = catalog(client)
                first = saved_peer(client, server, 'FirstPeer')
                other = saved_peer(client, server, 'OtherPeer')
                names(irc, connection, '#send', ['@Collector', 'FirstPeer', 'OtherPeer'])
                scope = select(client, server, channel, 'feedback-owner')
                if operation == 'whois':
                    client.send_request('lookup', 'members.whois', params=target(client, scope, 'FirstPeer'))
                    irc.wait('Collector', 'WHOIS FirstPeer')
                else:
                    opened = client.command('conversation.open', server=server, conversation=channel,
                                            generation=scope['generation'])['data']
                    params = dict(scope, join=opened['state']['controls']['join'], nickname='FirstPeer')
                    client.send_request('invite', 'channel.invite', params=params)
                    irc.wait('Collector', 'INVITE FirstPeer #send')
                payload = 'explicit private payload'
                barrier_index = len(irc.barriers)
                pending = send(client, server, first, payload)
                ping(irc, connection, 'Collector', 'active-feedback-owner')
                check(not irc.wire_messages(), 'Peer wrote through an active same-nickname action')
                client.command('conversation.open', server=server, conversation=first, generation='retired-owner')
                # A written INVITE reserves feedback until its eight-second deadline.
                # Observe the fresh write with delivery margin before checking its outcome.
                irc.wait('Collector', 'PRIVMSG FirstPeer :' + payload, timeout=12)
                barrier = irc.barrier(barrier_index)
                irc.send(connection, b':local 401 Collector FirstPeer :private late refusal\r\n')
                irc.pong(connection, barrier)
                settled(client, server, first, pending, 'unknown')
                again = send(client, server, first, payload)
                barrier = irc.barrier(barrier_index + 1)
                irc.send(connection, b':local 401 Collector FirstPeer :another late private refusal\r\n')
                irc.pong(connection, barrier)
                settled(client, server, first, again, 'unknown')
                check(len(irc.wire_messages()) == 2, 'A fresh explicit retry did not write exactly once')
                clean = send(client, server, first, payload)
                barrier = irc.barrier(barrier_index + 2)
                irc.pong(connection, barrier)
                settled(client, server, first, clean, 'sent')
                history = client.command('conversation.open', server=server, conversation=first,
                                         generation='explicit-retry-history')['data']['entries']
                for identifier, expected in ((pending, 'unknown'), (again, 'unknown'), (clean, 'sent')):
                    rows = [row for row in history if row.get('submission') == identifier]
                    check(len(rows) == 1 and rows[0]['outcome'] == expected and rows[0]['text'] == payload,
                          'A new intent changed or duplicated an earlier send outcome')
                success = send(client, server, other, 'unrelated private payload')
                barrier = irc.barrier(barrier_index + 3)
                irc.send(connection, b':local 401 Collector FirstPeer :another late private refusal\r\n')
                irc.pong(connection, barrier)
                settled(client, server, other, success, 'sent')
                refusal = send(client, server, other, 'rejected private payload')
                barrier = irc.barrier(barrier_index + 4)
                irc.send(connection, b':local 401 Collector OtherPeer :private current refusal\r\n')
                irc.pong(connection, barrier)
                settled(client, server, other, refusal, 'failed')
                history = client.command('conversation.open', server=server, conversation=other,
                                         generation='failed-peer-history')['data']['entries']
                rows = [row for row in history if row.get('submission') == refusal]
                check(len(rows) == 1 and rows[0]['outcome'] == 'failed',
                      'Post-write rejection did not mark its single outgoing history row failed')
                for _ in range(2):
                    settled(client, server, first, pending, 'unknown')
                    settled(client, server, first, again, 'unknown')
                    settled(client, server, other, refusal, 'failed')
                check(len(irc.wire_messages()) == 5, 'Feedback recovery retransmitted private chat')
        output = ''.join(path.read_text(encoding='utf-8', errors='replace')
                         for path in Path(values['log_path']).glob('*') if path.is_file())
        for marker in ('explicit private payload', 'private late refusal', 'private current refusal'):
            check(marker not in output, 'Private feedback or payload appeared in ordinary logs')
    print('PASS: active', operation, 'serializes sends; fresh same-peer retries write once, old refusals stay Unknown and lookup never resends')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-peer-feedback-') as temporary:
        root = Path(temporary)
        certificate(root, 'openssl')
        for operation in ('whois', 'invite'):
            directory = root / operation
            directory.mkdir()
            run(args.executable.resolve(), directory, root, operation)


if __name__ == '__main__':
    main()
