"""Exercise account subscriptions alongside conversations over the public TLS endpoint."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import copy
import json
from contextlib import closing
from pathlib import Path
import socket
import sqlite3
import ssl
import tempfile

from fixture_sql import connect_archive, seed_log
from channel_part import state
from channel_unread import acknowledge, row_id
from conversation_wss import opened
from keyed_join import check_logs, no_keys
from multiple_servers import Network, add_profile, join_dev
from server_connections import checked_control
from server_profiles import rename
from server_retry import submit_retry
from server_status import RegistrationIrc, edit
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import ping
from stage3_auth import login, request, web_server
from stage3_history import prepare
from wss_client import Client, Account


def account_open(client, generation="account", **extra):
    client.send_request("account-" + generation, "account.open", params=dict(generation=generation, **extra))
    reply = client.result("account-" + generation)
    check(reply["type"] == "result", reply)
    return reply["data"]


def until_account(client, predicate):
    for _ in range(100):
        event = client.events.pop(0) if client.events else client.receive()
        check(event["type"] == "event" and event["event"] in ("account.batch", "conversation.batch"), event)
        if event["event"] == "account.batch":
            consistent(event["data"])
            if predicate(event["data"]):
                return event["data"]
    raise AssertionError("Account did not converge")


def server(data, key):
    return next(s for s in data["state"]["servers"] if s["key"] == key)


def catalog_case(executable, directory):
    with closing(RegistrationIrc()) as a, closing(Network()) as b:
        a.hold = False
        values = prepare(executable, directory, a, directory, "#send")
        original = values["irc_server_name"]
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, a, values):
            cookie = login(values)
            token = csrf(cookie)
            context = ssl._create_unverified_context()
            client = Client("https://127.0.0.1:44444", cookie, context)
            try:
                initial = account_open(client)
                applied = Account("account")
                check(applied.apply(initial), "Account snapshot not applied")
                other = add_profile(cookie, token, b.port, archive)
                added = until_account(client, lambda d: any(s["key"] == other for s in d["state"]["servers"]))
                check(server(added, other)["connection"]["state"] == "stopped", added)
                check(server(added, other)["connection"]["channel_types"] is None, "Stopped server exposed a current prefix set")
                checked_control(cookie, token, other, "connect")
                b.wait_registered("OtherNick")
                second = join_dev(cookie, token, other, "private-key-b")
                state(cookie, second, "Joined")
                joined = until_account(client, lambda d: any(c["kind"] == "channel" and c["id"] == second and c["membership"]["state"] == "joined"
                                                            for c in server(d, other)['conversations']))
                a.send(a.connections[0], b":local 005 Collector CHANTYPES=#& :channel types\r\n")
                b.send(b.connections[0], b":local 005 OtherNick CHANTYPES=#~ :channel types\r\n")
                until_account(client, lambda d: server(d, original)["connection"]["channel_types"] == "#&" and
                              server(d, other)["connection"]["channel_types"] == "#~")
                b.send(b.connections[0], b":local 005 OtherNick CHANTYPES=#, :channel types\r\n")
                ping(b, b.connections[0], "OtherNick", "unchanged-prefixes")
                with closing(Client("https://127.0.0.1:44444", cookie, context)) as observer:
                    current = account_open(observer, "prefix-check")
                    check(server(current, other)["connection"]["channel_types"] == "#~" and
                          server(current, original)["connection"]["channel_types"] == "#&", "Invalid prefixes changed the effective sets")
                b.send(b.connections[0], b":local 005 OtherNick CHANTYPES= :channel types\r\n")
                empty = until_account(client, lambda d: server(d, other)["connection"]["channel_types"] == "")
                check(server(empty, original)["connection"]["channel_types"] == "#&", "Empty prefix set affected another server")
                b.send(b.connections[0], b":local 005 OtherNick CHANTYPES=#~ :channel types\r\n")
                until_account(client, lambda d: server(d, other)["connection"]["channel_types"] == "#~")
                print("PASS: account channel prefixes stay representable and isolated through valid, invalid and empty advertisements")
                opened(client, "conversation", other, second, "conversation")
                check(rename(cookie, token, other, "Renamed B")[0] == 303, "Rename failed")
                renamed = until_account(client, lambda d: server(d, other)["name"] == "Renamed B")
                before = server(renamed, original)["edit_revision"]
                edit(cookie, token, original, a.port, "DeniedNick")
                edited = until_account(client, lambda d: server(d, original)["edit_revision"] != before)
                check(server(edited, original)["connection"]["state"] == "connected", "Edit interrupted active connection")
                # Editing a preferred nickname is signalled without exposing the saved editor value.
                no_keys([str(edited)], ["DeniedNick", "private-key-b", a.secret])
                a.connections[0].shutdown(socket.SHUT_RDWR)
                waiting = until_account(client, lambda d: server(d, original)["connection"]["state"] == "waiting_to_retry")
                check(server(waiting, original)["connection"]["retry_eligible"], waiting)
                submit_retry(cookie, token, original, server(waiting, original)["connection"]["retry_token"])
                denied = until_account(client, lambda d: server(d, original)["connection"]["state"] == "needs_attention")
                check(server(denied, other)["connection"]["state"] == "connected", denied)
                edit(cookie, token, original, a.port, "RecoveredNick")
                submit_retry(cookie, token, original, server(denied, original)["connection"]["retry_token"])
                until_account(client, lambda d: server(d, original)["connection"]["state"] == "connected")
                checked_control(cookie, token, original, "stop")
                until_account(client, lambda d: server(d, original)["connection"]["state"] == "stopped")
                b.send(b.connections[0], b":Peer!p@local PRIVMSG #dev :conversation survives account changes\r\n")
                while True:
                    event = client.events.pop(0) if client.events else client.receive()
                    if event.get("event") == "conversation.batch" and any(e["text"] == "conversation survives account changes" for e in event["data"]["entries"]):
                        break
                # Invalid subscription does not replace the current generation.
                client.send_request("bad-account", "account.open", params=dict(generation="invalid", extra=True))
                check(client.result("bad-account")["error"]["code"] == "invalid_request", "Unknown account params accepted")
                check(rename(cookie, token, original, "Renamed B")[0] == 303, "Duplicate rename failed")
                labels = until_account(client, lambda d: server(d, original)["name"] == "Renamed B")
                check(server(labels, original)["label"] != server(labels, other)["label"], "Duplicate names lost disambiguation")
                check(applied.apply(labels) and not applied.apply(initial), "Delayed account snapshot restored older state")
            finally:
                client.close()
            client = Client("https://127.0.0.1:44444", cookie, context)
            try:
                fresh = account_open(client, "reconnected")
                check(server(fresh, other)["name"] == "Renamed B" and any(c["id"] == second for c in server(fresh, other)['conversations']), fresh)
                client.send_request("catalog")
                catalog = client.result("catalog")["data"]["servers"]
                check([(s["key"], s["name"], [(c["id"], c["kind"], c["target"]) for c in s['conversations']]) for s in fresh["state"]["servers"]] ==
                      [(s["key"], s["name"], [(c["id"], c["kind"], c["target"]) for c in s['conversations']]) for s in catalog], "Account and saved catalog diverged")
            finally:
                client.close()
        check_logs(directory, [a.secret, "private-key-b"])
    print("PASS: same-socket catalog, quiet worker states, rename/edit invalidation, retry/stop, labels and reconnect")


def unread(data, channel):
    return next(c for c in data["state"]["unread"]['conversations'] if c['conversation'] == channel)


def consistent(data):
    state = data["state"]
    for profile in state["servers"]:
        types = profile["connection"]["channel_types"]
        check(types is None or all("!" <= prefix <= "~" and prefix not in ",:" for prefix in types),
              "Account JSON contained unusable channel prefixes")
    check(state["unread"]["revision"] == state["mentions"]["revision"], "Mixed unread/mention revisions")
    positions = {c['conversation']: int(c["read_position"]) for c in state["unread"]['conversations']}
    check(all(int(m["message"]) > positions[m['conversation']] for m in state["mentions"]["entries"]),
          "A cleared mention survived its read position")
    check(len(state["mentions"]["entries"]) <= 50, "Unbounded mention page")


def unread_case(executable, directory):
    with closing(Network()) as a, closing(Network()) as b:
        values = prepare(executable, directory, a, directory, "#send")
        original = values["irc_server_name"]
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, a, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            other = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, other, "connect")
            b.wait_registered("OtherNick")
            first, second = join_dev(cookie, token, original, ""), join_dev(cookie, token, other, "")
            for channel in (first, second):
                state(cookie, channel, "Joined")
            with closing(connect_archive(archive)) as db, db:
                seed_log(db, 2 ** 53, 'other owner', 'private', '#private', 1, 'Peer', 5, 'foreign', 1, 0)
            context = ssl._create_unverified_context()
            client = Client("https://127.0.0.1:44444", cookie, context)
            reader = Client("https://127.0.0.1:44444", login(values), context)
            try:
                initial = account_open(client)
                same_account = account_open(reader, "reader")
                check(initial["scope"] and same_account["scope"] and initial["scope"] != same_account["scope"],
                      "The existing sign-in coordination scope was not preserved")
                opened(client, "selected", original, first, "selected")
                for index in range(55):
                    a.send(conn, f":Peer!p@local PRIVMSG #dev :Collector: mention-{index}\r\n".encode())
                for index in range(75):
                    a.send(conn, f":Peer!p@local PRIVMSG #dev :context-{index}\r\n".encode())
                ping(a, conn, "Collector", "before-nick-change")
                a.rename(conn, "NewNick")
                ping(a, conn, "NewNick", "after-nick-change")
                a.send(conn, b":Peer!p@local PRIVMSG #dev :Collector: no longer current\r\n"
                             b":Peer!p@local PRIVMSG #dev :NewNick: current nickname\r\n")
                ping(a, conn, "NewNick", "all-a")
                b.send(b.connections[0], b":local 005 OtherNick CASEMAPPING=unknown :supported\r\n"
                       b":Peer!p@local PRIVMSG #dev :othernick: wrong case\r\n"
                       b":Peer!p@local PRIVMSG #dev :OtherNick: first B\r\n")
                ping(b, b.connections[0], "OtherNick", "all-b")
                live = until_account(client, lambda d: unread(d, first)["count"] == "132" and unread(d, second)["count"] == "2")
                check(live["generation"] == "account" and len(live["state"]["mentions"]["entries"]) == 50,
                      "Incoming mentions did not update the current account page")
                snapshot = account_open(client, "latest")
                consistent(snapshot)
                check(unread(snapshot, first)["count"] == "132" and unread(snapshot, second)["count"] == "2", snapshot)
                mentions = snapshot["state"]["mentions"]
                check(mentions["more"] and len(mentions["entries"]) == 50, mentions)
                boundary = mentions["entries"][-1]["message"]
                older = account_open(client, "older", mentions_before=boundary)
                consistent(older)
                old = older["state"]["mentions"]["entries"]
                check(len(old) == 7 and not older["state"]["mentions"]["more"], old)
                oldest = row_id(archive, "Collector: mention-0")
                target = next(m for m in old if m["message"] == oldest)
                check(int(oldest) > 2**53 and target['conversation'] == first and target["server"] == original, target)
                status, _, history = request(path=target["target"].split("#")[0], cookie=cookie)
                check(status == 200 and 'id="message-' + oldest + '"' in history and 'context-74' not in history,
                      "Older mention did not open its exact history context")
                check(acknowledge(cookie, token, first, oldest)[0] == 200, "Partial read failed")
                partial = until_account(client, lambda d: unread(d, first)["read_position"] == oldest)
                consistent(partial)
                check(all(m["message"] != oldest for m in partial["state"]["mentions"]["entries"]), partial)
                last_a = row_id(archive, "NewNick: current nickname")
                before_read = account_open(reader, "reader-live")
                applied = Account("reader-live")
                applied.apply(before_read)
                def arrival():
                    b.send(b.connections[0], b":Peer!p@local PRIVMSG #dev :OtherNick: concurrent B\r\n")
                    ping(b, b.connections[0], "OtherNick", "concurrent-b")
                with ThreadPoolExecutor(max_workers=2) as workers:
                    incoming = workers.submit(arrival)
                    reading = workers.submit(acknowledge, cookie, token, first, last_a)
                    incoming.result()
                    status, _, body = reading.result()
                check(status == 200, "Concurrent read failed")
                ack = json.loads(body)
                check(not applied.acknowledge(ack, "previous-process"), "Read response crossed process epochs")
                check(applied.acknowledge(ack, applied.epoch), "Read result rejected")
                delayed = copy.deepcopy(before_read)
                delayed["revision"] = str(int(before_read["revision"]) + 1)
                check(applied.apply(delayed) and all(m['conversation'] != first for m in applied.state["mentions"]["entries"]),
                      "Delayed snapshot restored a cleared mention")
                final = until_account(client, lambda d: unread(d, first)["count"] == "0" and unread(d, second)["count"] == "3")
                consistent(final)
                check(len(final["state"]["mentions"]["entries"]) == 0, "Older page gained newer mentions")
                current = account_open(reader, "current")
                consistent(current)
                check([m['conversation'] for m in current["state"]["mentions"]["entries"]] == [second, second], current)
                check(all("wrong case" not in m["text"] and "no longer" not in m["text"] for m in current["state"]["mentions"]["entries"]),
                      "Mentions were rematched with the wrong nickname")
                last_b = row_id(archive, "OtherNick: concurrent B")
                check(acknowledge(cookie, token, second, last_b)[0] == 200, "B read failed")
                reader.close()
                reader = Client("https://127.0.0.1:44444", login(values), context)
                reconnected = account_open(reader, "reconnected")
                consistent(reconnected)
                check(not reconnected["state"]["mentions"]["entries"] and unread(reconnected, second)["count"] == "0", reconnected)
                check(unread(reconnected, first)["read_position"] == last_a, "Reconnect lost another tab's read")
                revision = reconnected["state"]["unread"]["revision"]
                request(path="/unread", cookie=cookie)
                request(path="/mentions/updates", cookie=cookie)
                check(acknowledge(cookie, token, first, oldest)[0] == 200, "Delayed read failed")
                refreshed = account_open(reader, "quiet")
                check(refreshed["state"]["unread"]["revision"] == revision, "Reads and snapshots advanced mutation revision")
            finally:
                client.close()
                reader.close()
    print("PASS: atomic account unread/mention pages, receipt-time matching, exact old targets, cross-tab read/reconnect and stale delivery")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-account-") as temporary:
        directory = Path(temporary)
        certificate(directory, "openssl")
        catalog_case(args.executable.resolve(), directory)
        unread_directory = directory / "unread"
        unread_directory.mkdir()
        certificate(unread_directory, "openssl")
        unread_case(args.executable.resolve(), unread_directory)


if __name__ == "__main__":
    main()
