"""Exercise account subscriptions alongside conversations over the public TLS endpoint."""

import argparse
from contextlib import closing
from pathlib import Path
import socket
import ssl
import tempfile

from channel_part import state
from conversation_wss import opened
from keyed_join import check_logs, no_keys
from multiple_servers import Network, add_profile, join_dev
from server_connections import checked_control
from server_profiles import rename
from server_retry import submit_retry
from server_status import RegistrationIrc, edit
from stage1_integration import certificate, check
from stage1_send import csrf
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
        if event["event"] == "account.batch" and predicate(event["data"]):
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
                checked_control(cookie, token, other, "connect")
                b.wait_registered("OtherNick")
                second = join_dev(cookie, token, other, "private-key-b")
                state(cookie, second, "Joined")
                joined = until_account(client, lambda d: any(c["id"] == second and c["membership"]["state"] == "joined"
                                                            for c in server(d, other)["channels"]))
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
                check(server(fresh, other)["name"] == "Renamed B" and any(c["id"] == second for c in server(fresh, other)["channels"]), fresh)
                client.send_request("catalog")
                catalog = client.result("catalog")["data"]["servers"]
                check([(s["key"], s["name"], [(c["id"], c["name"]) for c in s["channels"]]) for s in fresh["state"]["servers"]] ==
                      [(s["key"], s["name"], [(c["id"], c["name"]) for c in s["channels"]]) for s in catalog], "Account and saved catalog diverged")
            finally:
                client.close()
        check_logs(directory, [a.secret, "private-key-b"])
    print("PASS: same-socket catalog, quiet worker states, rename/edit invalidation, retry/stop, labels and reconnect")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-account-") as temporary:
        directory = Path(temporary)
        certificate(directory, "openssl")
        catalog_case(args.executable.resolve(), directory)


if __name__ == "__main__":
    main()
