"""Verify confirmed send availability independently of stored history."""

import argparse
import json
from pathlib import Path
import tempfile

from stage1_integration import check
from stage1_send import SendingIrc, completed, csrf, selected_conversation, submit
from stage2_integration import eventually, ping
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_history import prepare


def availability(cookie):
    status, headers, body = request(path='/send-availability?conversation=' + selected_conversation(cookie), cookie=cookie)
    check(status == 200 and headers.get('Cache-Control') == 'no-store', (status, body))
    return json.loads(body)['available']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='sudagureum-availability-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        irc = SendingIrc(hold_join=True)
        values = prepare(args.executable.resolve(), root, irc, root, '#send')
        try:
            with web_server(args.executable.resolve(), root, irc, values) as conn:
                cookie = login(values)
                token = csrf(cookie)
                check(not availability(cookie), 'Held JOIN reported available')
                irc.confirm(conn, '#send')
                eventually(lambda: availability(cookie), 'Own JOIN did not enable sending')
                _, _, first = submit(cookie, token, 'stored before outage')
                completed(cookie, first)
                for event in (':Collector!test@localhost PART #send :removed',
                              ':Operator!test@localhost KICK #send Collector :removed'):
                    irc.send(conn, (event + '\r\n').encode())
                    ping(irc, conn, 'Collector', 'membership-removed-' + str(len(event)))
                    check(not availability(cookie), 'Removed member remained available')
                    status, _, body = request(path='/history', cookie=cookie)
                    check(status == 200 and 'stored before outage' in body and 'id="draft"' in body,
                          'Outage hid stored history or composer')
                    _, _, rejected = submit(cookie, token, 'keep draft')
                    completed(cookie, rejected, 'failed')
                    irc.confirm(conn, '#send')
                    eventually(lambda: availability(cookie), 'Re-entry did not enable sending')
                    check(len(irc.wire_messages()) == 1, 'Re-entry replayed an attempt')
                conn.shutdown(2)
                eventually(lambda: not availability(cookie), 'Disconnect remained available')
                sign_out(cookie)
                check(request(path='/send-availability', cookie=cookie)[0] == 401, 'Signed-out availability leaked')
        finally:
            irc.close()
    print('PASS: held JOIN, PART/KICK, re-entry without replay, readable history, disconnect and protected availability')


if __name__ == '__main__':
    main()
