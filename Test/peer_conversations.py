"""Controlled local IRC, public WSS and optional browser checks for cumulative S3 peer phases.

Run only when the operator owns the canonical test service. This module has no import-time activity.
"""
import argparse
from contextlib import closing
from dataclasses import dataclass
import json
import os
from pathlib import Path
import ssl
import subprocess
import tempfile
import threading
import time
import uuid

from archive_schema import current_archive_schema
from fixture_sql import connect_archive, seed_config
from stage1_integration import check
from stage1_send import SendingIrc
from stage2_integration import eventually, ping
from stage3_auth import certificate, login, request, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD
from members_wss import names, roster
from wss_client import Client, channel_conversations

PHASES = ('read', 'reply', 'query', 'member', 'msg')
BASE = 'https://localhost:44444'


def phases_through(phase):
    return PHASES[:PHASES.index(phase) + 1]


def result(envelope):
    check(envelope.get('type') == 'result', envelope)
    return envelope['data']


def current_catalog(client):
    return result(client.command('catalog.list'))['servers']


def peer_record(client, server, target):
    selected = next(row for row in current_catalog(client) if row['key'] == server)
    return next(row for row in selected['conversations'] if row['kind'] == 'peer' and row['target'] == target)


def unread_snapshot(client):
    return result(client.command('account.open', generation='peer-account-' + uuid.uuid4().hex))


def counts(snapshot):
    return {row['conversation']: row for row in snapshot['state']['unread']['conversations']}


def open_history(client, server, conversation, generation):
    data = result(client.command('conversation.open', server=server, conversation=conversation, generation=generation))
    check(data['server'] == server and data['conversation'] == conversation and data['generation'] == generation, data)
    check(not data['more'], 'Small peer fixture unexpectedly needs pagination')
    return data


def dm(irc, connection, nickname, text):
    check(not any(c in nickname + text for c in '\0\r\n'), 'Fixture injection must be one IRC line')
    irc.send(connection, f':{nickname}!peer@local PRIVMSG Collector :{text}\r\n'.encode())
    ping(irc, connection, 'Collector', 'peer-receipt-' + uuid.uuid4().hex)


def writes(irc, target=None, text=None):
    rows = [line for nick, line in irc.wire_messages() if nick == 'Collector']
    if target is not None:
        prefix = 'PRIVMSG ' + target + ' :'
        rows = [line for line in rows if line.startswith(prefix)]
        if text is not None:
            rows = [line for line in rows if line == prefix + text]
    return rows


def action_checkpoint(irc):
    with irc.changed:
        return [[nick, line] for nick, line in irc.frames if nick == 'Collector' and line.split(' ', 1)[0] in ('JOIN', 'WHOIS', 'PRIVMSG')]


def assert_one_write(case, target, text):
    eventually(lambda: len(writes(case.irc, target, text)) == 1, 'Missing or duplicate private IRC write')
    ping(case.irc, case.connection, 'Collector', 'peer-once-' + uuid.uuid4().hex)
    check(len(writes(case.irc, target, text)) == 1, 'Private message was replayed')


def settled(case, conversation, identifier):
    saved = []
    def done():
        reply = case.client.get_submission(case.server, conversation, identifier)
        if reply.get('type') == 'result' and reply['data']['state'] != 'pending' and not reply['data']['feedback_pending']:
            saved.append(reply['data'])
            return True
        return False
    eventually(done, 'Private submission did not settle')
    check(saved[-1]['state'] == 'sent', saved[-1])
    return saved[-1]


@dataclass
class Case:
    irc: object
    connection: object
    values: dict
    cookie: str
    client: object
    server: str
    channel: str
    peer: str
    phase: str
    first_text: str
    first_before: int
    first_after: int


# PHASE read

def read_case(case):
    record = peer_record(case.client, case.server, 'FirstPeer')
    check(record['id'] == case.peer, 'Saved peer ID changed')
    initial = unread_snapshot(case.client)
    check(counts(initial)[case.peer]['count'] == '1', 'Offline first private receipt not unread after restart')
    channel_before = dict(counts(initial)[case.channel])
    mentions_before = list(initial['state']['mentions']['entries'])
    check(case.first_text not in json.dumps(initial), 'Private body leaked into account metadata')
    check(case.first_text not in json.dumps(current_catalog(case.client)), 'Private body leaked into catalog')
    opened = open_history(case.client, case.server, case.peer, 'read-peer')
    check(opened['kind'] == 'peer' and opened['position']['gap'] == '0', opened)
    check(not {'topic', 'membership', 'collection', 'controls'}.intersection(opened['state']), 'Peer contains channel-only state')
    entries = opened['entries']
    check(len(entries) == 1 and entries[0]['sender'] == 'FirstPeer' and entries[0]['text'] == case.first_text and entries[0]['direction'] == 'incoming', entries)
    check(case.first_before <= int(entries[0]['timestamp']) <= case.first_after + 2000, 'Wrong private receipt time')
    denied = case.client.command('conversation.read', server=case.server, conversation=case.channel, displayed=entries[0]['id'])
    check(denied.get('error', {}).get('code') == 'invalid_read_position', denied)
    read = result(case.client.acknowledge_read(case.server, case.peer, entries[0]['id']))
    check(read['conversation'] == case.peer and read['unread'] == '0', read)
    after = unread_snapshot(case.client)
    check(counts(after)[case.channel] == channel_before and after['state']['mentions']['entries'] == mentions_before, 'Private read changed channel counts or mentions')
    channel = open_history(case.client, case.server, case.channel, 'read-channel')
    check(all(row['text'] != case.first_text for row in channel['entries']), 'Private receipt entered channel history')
    foreign = case.client.command('conversation.open', server='foreign-server', conversation=case.peer, generation='foreign')
    check(foreign.get('error', {}).get('code') == 'conversation_not_found', foreign)
    status, _, page = request(path='/history?conversation=' + case.peer, cookie=case.cookie)
    check(status == 200 and case.first_text in page and 'id="channel-topic"' not in page and 'id="channel-members"' not in page, 'HTTPS private history not independently readable')


# PHASE reply

def reply_case(case):
    for action, body, echo in ((False, 'API private reply once', True), (True, 'API waves  twice', False)):
        case.irc.echo = echo
        identifier = uuid.uuid4().hex
        operation = 'submission.action' if action else 'submission.send'
        result(case.client.command(operation, server=case.server, conversation=case.peer, id=identifier, text=body))
        payload = '\x01ACTION ' + body + '\x01' if action else body
        saved = settled(case, case.peer, identifier)
        check(saved['text'] == payload, 'Canonical private ACTION/plain recovery text changed')
        assert_one_write(case, 'FirstPeer', payload)
    case.irc.echo = True
    identifier, text = uuid.uuid4().hex, 'API lost private reply'
    lost = Client(BASE, case.cookie, ssl._create_unverified_context())
    try:
        lost.send_request('lost-private', 'submission.send', params=dict(server=case.server, conversation=case.peer, id=identifier, text=text))
        assert_one_write(case, 'FirstPeer', text)
    finally:
        lost.dispose()
    saved = settled(case, case.peer, identifier)
    check(saved['id'] == identifier and saved['archive_id'], saved)
    assert_one_write(case, 'FirstPeer', text)
    dm(case.irc, case.connection, 'FirstPeer', 'API later private reply')
    history = open_history(case.client, case.server, case.peer, 'reply-history')
    check(sum(row.get('submission') == identifier for row in history['entries']) == 1, 'Lost response duplicated outgoing history')
    check(any(row['text'] == 'API later private reply' for row in history['entries']), 'Later reply missing')
    source = open_history(case.client, case.server, case.channel, 'reply-source')
    check(not any(row['text'] in (text, 'API later private reply') for row in source['entries']), 'Private send/reply leaked into source channel')


# PHASE query

def query_case(case):
    open_history(case.client, case.server, case.channel, 'query-source')
    before = action_checkpoint(case.irc)
    first = result(case.client.command('peer.ensure', server=case.server, generation='query-source', nickname='QueryOnly'))
    again = result(case.client.command('peer.ensure', server=case.server, generation='query-source', nickname='qUERYoNLY'))
    check(first['server'] == case.server and first['kind'] == 'peer' and first['conversation'] == again['conversation'], 'Query did not reuse canonical peer identity')
    empty = open_history(case.client, case.server, first['conversation'], 'query-empty')
    check(empty['entries'] == [], 'Opening empty private history emitted/stored chat')
    ping(case.irc, case.connection, 'Collector', 'query-no-irc')
    check(action_checkpoint(case.irc) == before, 'Query emitted JOIN, WHOIS or PRIVMSG')
    check(set(first) == {'server', 'conversation', 'kind', 'target'}, 'Ensure response invented a selection generation')
    case.irc.send(case.connection, b':Collector!test@localhost PART #send :leave before query\r\n')
    ping(case.irc, case.connection, 'Collector', 'query-without-join')
    open_history(case.client, case.server, case.peer, 'saved-peer-query')
    before = action_checkpoint(case.irc)
    detached = result(case.client.command('peer.ensure', server=case.server,
                                         generation='saved-peer-query', nickname='DetachedQuery'))
    check(detached['kind'] == 'peer' and detached['target'] == 'DetachedQuery', detached)
    stale = case.client.command('peer.ensure', server=case.server, generation='query-source', nickname='StaleQuery')
    check(stale.get('error', {}).get('code') == 'stale_scope', stale)
    ping(case.irc, case.connection, 'Collector', 'saved-query-no-irc')
    check(action_checkpoint(case.irc) == before, 'Saved peer Query required JOIN or WHOIS')
    case.irc.confirm(case.connection, '#send')
    ping(case.irc, case.connection, 'Collector', 'restore-query-channel')


# PHASE member

def member_case(case):
    names(case.irc, case.connection, '#send', ['Collector', 'Peer'])
    open_history(case.client, case.server, case.channel, 'member-source')
    scope = dict(server=case.server, channel=case.channel, generation='member-source')
    snapshot = roster(case.client, scope)
    target = next(row for row in snapshot['members'] if row['nickname'] == 'Peer')
    params = dict(scope, membership=snapshot['membership'], member=target['member'])
    before = action_checkpoint(case.irc)
    opened = result(case.client.command('peer.ensure', **params))
    check(opened['kind'] == 'peer' and opened['target'] == 'Peer', opened)
    case.irc.send(case.connection, b':Peer!peer@local NICK :MovedPeer\r\n')
    ping(case.irc, case.connection, 'Collector', 'member-replaced')
    stale = case.client.command('peer.ensure', **params)
    check(stale.get('error', {}).get('code') == 'stale_scope', stale)
    check(action_checkpoint(case.irc) == before, 'Member Message emitted chat, JOIN or WHOIS')
    case.irc.send(case.connection, b':MovedPeer!peer@local NICK :Peer\r\n')
    ping(case.irc, case.connection, 'Collector', 'restore-browser-member')


# PHASE msg

def msg_case(case):
    # Msg is a browser command over peer.ensure + ordinary saved submission.send, never a new API operation.
    open_history(case.client, case.server, case.channel, 'msg-source')
    peer = result(case.client.command('peer.ensure', server=case.server, generation='msg-source', nickname='MsgOnly'))
    check(peer['kind'] == 'peer', peer)
    identifier, text = uuid.uuid4().hex, '/literal  API private body'
    result(case.client.send_submission(case.server, peer['conversation'], identifier, text))
    settled(case, peer['conversation'], identifier)
    assert_one_write(case, 'MsgOnly', text)
    recovered = result(case.client.get_submission(case.server, peer['conversation'], identifier))
    check(recovered['text'] == text, 'Literal private body changed during lookup')
    source = open_history(case.client, case.server, case.channel, 'msg-source-again')
    check(not any(row['text'] == text for row in source['entries']), 'Cross-destination send entered source history')


# COMMON runner

def browser_command(case, command):
    name, *args = command
    if name == 'dm':
        dm(case.irc, case.connection, args[0], args[1])
    elif name == 'names':
        names(case.irc, case.connection, '#send', args[0])
    elif name == 'rename':
        case.irc.send(case.connection, f':{args[0]}!peer@local NICK :{args[1]}\r\n'.encode())
        ping(case.irc, case.connection, 'Collector', 'browser-member-rename')
    elif name == 'checkpoint':
        return action_checkpoint(case.irc)
    elif name == 'no-actions':
        ping(case.irc, case.connection, 'Collector', 'browser-no-actions')
        check(action_checkpoint(case.irc) == args[0], 'Unexpected JOIN/WHOIS/PRIVMSG')
    elif name == 'once':
        assert_one_write(case, args[0], args[1])
        return len(writes(case.irc, args[0], args[1]))
    elif name == 'unread':
        return counts(unread_snapshot(case.client))
    else:
        raise AssertionError('Unknown peer browser bridge operation: ' + name)
    return None


def run_browser(case, browser_channel):
    env = dict(os.environ, SUDA_TEST_USER=case.values['user_id'], SUDA_TEST_PASSWORD=PASSWORD,
               SUDA_TEST_SERVER=case.server, SUDA_TEST_CHANNEL=case.channel, SUDA_TEST_PEER=case.peer)
    script = Path(__file__).with_suffix('.cjs')
    with subprocess.Popen(['node', str(script), '--phase', case.phase, '--browser-channel', browser_channel],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, encoding='utf-8', env=env) as process:
        errors = []
        stderr_reader = threading.Thread(target=lambda: errors.append(process.stderr.read()), daemon=True)
        stderr_reader.start()
        watchdog = threading.Timer(90, process.kill)
        watchdog.start()
        try:
            for line in process.stdout:
                command = json.loads(line)
                with (Path(case.values['log_path']).parent / 'browser-bridge.txt').open('a', encoding='utf-8') as output:
                    output.write(command[0] + '\n')
                answer = browser_command(case, command)
                process.stdin.write(json.dumps(answer) + '\n')
                process.stdin.flush()
            process.wait(timeout=15)
        finally:
            watchdog.cancel()
            if process.poll() is None:
                process.kill()
                process.wait()
            stderr_reader.join(timeout=3)
            error = ''.join(errors)
            (Path(case.values['log_path']).parent / 'browser-output.txt').write_text(error, encoding='utf-8')
        check(process.returncode == 0, error or 'Browser runner exceeded its deadline')



def run_case(executable, root, certificates, phase, browser_channel=None):
    with closing(SendingIrc(echo=True)) as irc:
        values = prepare(executable, root, irc, certificates, '#send')
        text = 'first private receipt ' + phase
        before = int(time.time()) * 1000
        if phase == 'read':
            # A saved startup recipient remains eligible for ordinary private chat.
            archive = Path(values['data_path']) / 'Archive.db'
            with closing(connect_archive(archive)) as db:
                db.executescript(current_archive_schema())
                seed_config(db, values)
                db.execute('UPDATE ServerProfile SET startupCommands=?',
                           ('PRIVMSG FirstPeer :startup greeting\nPRIVMSG NickServ :IDENTIFY synthetic-private-secret',))
                db.commit()
            # No sign-in, API client or browser exists during this first DM. Restart before discovery.
            with web_server(executable, root, irc, values) as connection:
                irc.send(connection, b':Peer!p@local PRIVMSG #send :Collector: channel mention remains\r\n')
                irc.send(connection, b':NickServ!service@local PRIVMSG Collector :IDENTIFY synthetic-private-secret\r\n'
                                    b':local PRIVMSG Collector :registration status\r\n')
                dm(irc, connection, 'FirstPeer', text)
        with web_server(executable, root, irc, values) as connection:
            if phase != 'read':
                dm(irc, connection, 'FirstPeer', text)
            after = int(time.time() * 1000)
            cookie = login(values)
            with closing(Client(BASE, cookie, ssl._create_unverified_context())) as client:
                server = next(row for row in current_catalog(client) if row['key'] == values['irc_server_name'])
                channel = channel_conversations(server)[0]['id']
                peer = peer_record(client, server['key'], 'FirstPeer')['id']
                case = Case(irc, connection, values, cookie, client, server['key'], channel, peer, phase, text, before, after)
                globals()[phase + '_case'](case)
                if phase == 'read':
                    peers = [row for row in current_catalog(client)[0]['conversations'] if row['kind'] == 'peer']
                    check(len(peers) == 1 and peers[0]['target'] == 'FirstPeer', 'Service/startup feedback became a saved peer')
                if browser_channel:
                    run_browser(case, browser_channel)


        if phase == 'read':
            output = ''.join(path.read_text(encoding='utf-8', errors='replace')
                             for path in Path(values['log_path']).glob('*') if path.is_file())
            for marker in (text, 'browser private <b>& literal', 'synthetic-private-secret'):
                check(marker not in output, 'Private chat or credential appeared in ordinary logs')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--phase', choices=PHASES, default='read', help='Run this phase and every earlier phase')
    parser.add_argument('--browser-channel', help='Also run cumulative Playwright cases, e.g. chrome')
    args = parser.parse_args()
    executable = args.executable.resolve()
    with tempfile.TemporaryDirectory(prefix='sudagureum-peers-') as temporary:
        root = Path(temporary)
        certificate(root, 'openssl')
        for phase in phases_through(args.phase):
            directory = root / phase
            directory.mkdir()
            run_case(executable, directory, root, phase, args.browser_channel if phase == args.phase else None)
            print('PASS: controlled peer phase', phase, flush=True)


if __name__ == '__main__':
    main()
