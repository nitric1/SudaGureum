"""Minimal controlled IRC regressions for channel result ownership and completion."""
import argparse
from contextlib import closing
from pathlib import Path
import ssl
import tempfile
import time
from channel_controls_flows import Binding, pending, outcome, no_terminal
from channel_controls_peer import ControlledChannelIrc
from stage1_integration import certificate, check
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare
from wss_client import Client, channel_conversations, conversation_scope
from members_wss import roster


def scope(client, generation):
    server = client.command('catalog.list')['data']['servers'][0]
    selected = dict(server=server['key'], channel=channel_conversations(server)[0]['id'], generation=generation)
    opened = client.command('conversation.open', **conversation_scope(selected))
    return Binding(selected, opened['data']['state']['controls']['join'])


def whois(binding, client, nickname):
    params = binding.member(client, nickname)
    del params['join']
    return params


def ownership(first, second, a, b, irc):
    first.send_request('lookup', 'members.whois', params=whois(a, first, 'Peer'))
    eventually(lambda: len(irc.queries) == 1, 'Missing WHOIS')
    query = irc.queries[0]
    if irc.labels:
        ident, native = pending(second, irc, 'channel.invite', b.channel(nickname='Peer'), 'INVITE Peer #send')
        irc.reply(native, [':local 401 Collector Peer :Invite denied'])
        outcome(second, ident, 'refused')
        no_terminal(first, 'lookup')
        irc.reply(query, [':local 401 Collector Peer :Lookup absent'])
        check(first.result('lookup')['error']['code'] == 'whois_not_found', 'Wrong lookup outcome')
    else:
        before = len(irc.controls)
        result = second.command('channel.invite', **b.channel(nickname='Peer'))
        check(result['data']['state'] == 'busy', result)
        check(len(irc.controls) == before, 'Overlapping plain INVITE wrote IRC')
        irc.reply(query, [':local 401 Collector Peer :Lookup absent'])
        check(first.result('lookup')['error']['code'] == 'whois_not_found', 'Invite stole lookup refusal')
        result = second.command('channel.invite', **b.channel(nickname='Peer'))
        check(result['data']['state'] == 'unconfirmed', result)
        check(len(irc.controls) == before, 'Retired WHOIS allowed an ambiguous invite write')
        irc.reply(query, [':local 318 Collector Peer :End'])
        ping(irc, query.connection, 'Collector', 'drain-finished')
        ident, native = pending(second, irc, 'channel.invite', b.channel(nickname='Peer'), 'INVITE Peer #send')
        irc.reply(native, [':local 401 Collector Peer :Invite denied'])
        outcome(second, ident, 'refused')
        time.sleep(1.05)  # A new lookup must reach ownership arbitration, beyond the public rate limit.
        ident, native = pending(second, irc, 'channel.invite', b.channel(nickname='Alpha'), 'INVITE Alpha #send')
        count = len(irc.queries)
        result = first.command('members.whois', **whois(a, first, 'Alpha'))
        check(result['type'] == 'error' and result['error']['code'] == 'whois_draining', result)
        check(len(irc.queries) == count, 'WHOIS overlapped an active plain invite')
        irc.reply(native, [':local 401 Collector Alpha :Invite denied'])
        outcome(second, ident, 'refused')
        # Retired INVITE evidence also cannot be mistaken for a later WHOIS denial.
        ident, native = pending(second, irc, 'channel.invite', b.channel(nickname='Collector'), 'INVITE Collector #send')
        outcome(second, ident, 'unconfirmed')
        result = first.command('members.whois', **whois(a, first, 'Collector'))
        check(result['type'] == 'error' and result['error']['code'] == 'whois_draining', result)
        irc.reply(native, [':local 401 Collector Collector :Late invite denial'])
        ping(irc, native.connection, 'Collector', 'late-invite-fence')
        check(len(irc.queries) == count, 'Retired INVITE allowed a new ambiguous WHOIS')


def departure(first, second, a, b, irc, command):
    operation = 'channel.role' if command == 'MODE' else 'channel.kick'
    params = a.member(first, 'Peer', **({'mode': '-o'} if command == 'MODE' else {}))
    wire = 'MODE #send -o Peer' if command == 'MODE' else 'KICK #send Peer'
    ident, native = pending(first, irc, operation, params, wire)
    irc.send(native.connection, b':Peer!u@h PART #send\r\n')
    ping(irc, native.connection, 'Collector', 'between-part-and-denial')
    no_terminal(first, ident)
    irc.reply(native, [':local 441 Collector Peer #other :Unrelated denial'])
    ping(irc, native.connection, 'Collector', 'wrong-441-fence')
    no_terminal(first, ident)
    irc.reply(native, [':local 441 Collector Peer #send :Target departed'], batch=irc.labels)
    outcome(first, ident, 'refused')


def split_kick(first, second, a, b, irc, batch):
    ident, native = pending(first, irc, 'channel.kick', a.member(first, 'Peer'), 'KICK #send Peer')
    if batch:
        irc.reply(native, [':local BATCH +kick-proof labeled-response'])
    irc.reply(native, [':Collector!test@localhost KICK #send Peer :Removed'], label='')
    ping(irc, native.connection, 'Collector', 'between-kick-and-proof')
    no_terminal(first, ident)
    if batch:
        irc.send(native.connection, b':local BATCH -kick-proof\r\n')
    else:
        irc.reply(native, [':local ACK'])
    outcome(first, ident, 'confirmed')



def replaced_member(first, second, a, b, irc, command, proof, captured=False):
    operation = 'channel.role' if command == 'MODE' else 'channel.kick'
    params = a.member(first, 'Peer', **({'mode': '+v'} if command == 'MODE' else {}))
    wire = 'MODE #send +v Peer' if command == 'MODE' else 'KICK #send Peer'
    ident, native = pending(first, irc, operation, params, wire)
    if proof == 'batch':
        irc.reply(native, [':local BATCH +replacement-proof labeled-response'])
    if proof == 'ack-before':
        irc.reply(native, [':local ACK'])
        no_terminal(first, ident)
    event = ':Collector!test@localhost ' + (
        'MODE #send +v Peer' if command == 'MODE' else 'KICK #send Peer :Removed')

    def positive():
        irc.reply(native, [event], label=None if proof == 'label' else '')
        ping(irc, native.connection, 'Collector', 'positive-member-event')

    def replacement():
        if command == 'MODE' or not captured:
            irc.send(native.connection, b':Peer!old@localhost NICK :Renamed\r\n')
        irc.send(native.connection, b':Peer!replacement@localhost JOIN #send\r\n')
        ping(irc, native.connection, 'Collector', 'replacement-after-wire')

    if captured:
        positive()
        no_terminal(first, ident)
        replacement()
    else:
        replacement()
        positive()
    if proof == 'ack-after':
        irc.reply(native, [':local ACK'])
    if proof == 'batch':
        irc.send(native.connection, b':local BATCH -replacement-proof\r\n')
    outcome(first, ident, 'confirmed' if captured else 'unconfirmed')
    current = roster(second, b.scope)['members']
    peer = next((member for member in current if member['nickname'] == 'Peer'), None)
    if captured:
        check(peer and peer['member'] != params['member'] and peer.get('prefix', '') == '',
              'Delayed proof changed the replacement member')
    else:
        check(any(member['nickname'] == 'Renamed' for member in current), 'Replacement evidence removed the original member')
        if command == 'MODE':
            check(peer and peer['member'] != params['member'] and peer.get('prefix') == '+',
                  'Rejected correlation swallowed authoritative replacement MODE')
        else:
            check(peer is None, 'Rejected correlation swallowed authoritative replacement KICK')


def retired_topic(first, second, a, b, irc):
    ident, native = pending(first, irc, 'channel.topic', a.channel(text='held topic'), 'TOPIC #send :held topic')
    outcome(first, ident, 'unconfirmed')
    ident, native = pending(first, irc, 'channel.invite', a.channel(nickname='Peer'), 'INVITE Peer #send')
    irc.reply(native, [':local 443 Wrong Peer #send :Wrong recipient',
                       ':local 443 Collector Alpha #send :Wrong nickname',
                       ':local 443 Collector Peer #other :Wrong channel', ':local 443 Collector Peer'])
    ping(irc, native.connection, 'Collector', 'wrong-443-fence')
    no_terminal(first, ident)
    irc.reply(native, [':local 443 Collector Peer #send :Already present'])
    outcome(first, ident, 'refused')


def run(executable, directory, certificates, labels, flow):
    with closing(ControlledChannelIrc(labels, members=("Collector", "@Peer", "Alpha"))) as irc:
        values = prepare(executable, directory, irc, certificates, '#send')
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            with closing(Client('https://localhost:44444', cookie, ssl._create_unverified_context())) as first, closing(Client('https://localhost:44444', cookie, ssl._create_unverified_context())) as second:
                first.socket.settimeout(12); second.socket.settimeout(12)
                flow(first, second, scope(first, 'owner-a'), scope(second, 'owner-b'), irc)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--case', action='append')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-channel-replies-') as tmp:
        root=Path(tmp);certificate(root,'openssl')
        cases=[('plain-401',False,ownership),('labelled-401',True,ownership),('retired-topic-443',False,retired_topic),('labelled-443',True,retired_topic)]
        for command in ('MODE','KICK'):
            for labels in (False,True):
                cases.append((command+'-441-'+str(labels),labels,lambda *a,c=command: departure(*a,c)))
        for command in ('MODE', 'KICK'):
            for proof in ('plain', 'label', 'ack-before', 'ack-after', 'batch'):
                cases.append((command + '-replaced-' + proof, proof != 'plain',
                              lambda *args, command=command, proof=proof: replaced_member(*args, command, proof)))
            for proof in ('ack-after', 'batch'):
                cases.append((command + '-captured-' + proof, True,
                              lambda *args, command=command, proof=proof: replaced_member(*args, command, proof, True)))
        for batch in (False,True):
            cases.append(('split-kick-'+str(batch),True,lambda *a,b=batch: split_kick(*a,b)))
        for name,labels,flow in cases:
            if args.case and name not in args.case: continue
            directory=root/name;directory.mkdir()
            run(args.executable.resolve(),directory,root,labels,flow)
            print('PASS:',name,flush=True)


if __name__ == '__main__':
    main()
