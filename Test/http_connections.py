"""Exercise persistent HTTPS and authenticated WSS lifecycle on loopback."""

import argparse
from contextlib import closing, ExitStack
import json
import sqlite3
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import socket
import ssl
import tempfile
import time

from stage1_integration import check, config_text
from stage2_integration import MappingIrc, ping
from stage3_auth import certificate, login, request, sign_out, signed_in, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD
from stage1_send import csrf, Peer
from stage2_integration import eventually, rows
from multiple_servers import Network, add_profile, join_dev
from server_connections import checked_control
from channel_part import state
from channel_routing import response_json
from wss_client import Client, UpgradeRejected, sign_in


def connect():
    context = ssl._create_unverified_context()
    raw = socket.create_connection(("127.0.0.1", 44444), timeout=5)
    return context.wrap_socket(raw, server_hostname="localhost")


def read_response(stream):
    status = stream.readline()
    check(status.startswith(b"HTTP/1.1 200 "), f"Unexpected status: {status!r}")
    headers = {}
    while True:
        line = stream.readline()
        check(line, "Connection closed in response headers")
        if line == b"\r\n":
            break
        key, value = line.split(b":", 1)
        headers[key.strip().lower()] = value.strip()
    body = stream.read(int(headers[b"content-length"]))
    check(b"<h2>Sign in</h2>" in body, "Incomplete sign-in response")


def persistent_client():
    with connect() as connection:
        with connection.makefile("rb") as stream:
            # Queue the next request while the previous response is being written.
            request = b"GET /login HTTP/1.1\r\nHost: localhost\r\n\r\n"
            connection.sendall(request * 10)
            for _ in range(10):
                read_response(stream)
        connection.unwrap().close()



def expect_closed(client):
    try:
        client.receive_frame()
    except (TimeoutError, socket.timeout):
        raise AssertionError("Idle socket was not closed before its read timeout")
    except (EOFError, ConnectionError, ssl.SSLEOFError):
        pass
    else:
        raise AssertionError("Revoked idle socket remained open or delivered a later result")
    finally:
        client.dispose()


def expect_rejected(cookie, expected, **options):
    try:
        client = Client("https://127.0.0.1:44444", cookie, ssl._create_unverified_context(), **options)
    except UpgradeRejected as error:
        check(error.status == expected, (error.status, expected))
    else:
        client.dispose()
        raise AssertionError("Unexpected WebSocket acceptance")


def websocket_case(executable, directory, certs):
    with ExitStack() as stack:
        first_irc = stack.enter_context(closing(Network()))
        second_irc = stack.enter_context(closing(Network()))
        values = prepare(executable, directory, first_irc, certs, "#send")
        values["web_session_lifetime_sec"] = "8"
        archive = Path(values["data_path"]) / "Archive.db"
        secrets = ["fixture-channel-key-a", "fixture-channel-key-b", "fixture-server-password",
                   "fixture-nickserv-password", "fixture-command-text", "fixture-private-operation"]
        with web_server(executable, directory, first_irc, values) as first_conn:
            context = ssl._create_unverified_context()
            cookie = sign_in("https://127.0.0.1:44444", values["user_id"], PASSWORD, context)
            token = csrf(cookie)
            with closing(sqlite3.connect(archive)) as db, db:
                db.execute("UPDATE sqlite_sequence SET seq=? WHERE name='Channel'", (2**53 + 17,))
                db.execute("INSERT INTO Channel(userId,serverName,channel,desiredMembership,readPosition)"
                           " VALUES('another-account','private-server','#private-channel',0,0)")
            first_channel = join_dev(cookie, token, values["irc_server_name"], secrets[0])
            state(cookie, first_channel, "Joined")
            other_server = add_profile(cookie, token, second_irc.port, archive)
            checked_control(cookie, token, other_server, "connect")
            second_irc.wait_registered("OtherNick")
            second_channel = join_dev(cookie, token, other_server, secrets[1])
            state(cookie, second_channel, "Joined")
            profile = next(item for item in response_json(cookie, "/unread?settings=1")["server_names"]
                           if item["key"] == other_server)
            edit = dict(profile["settings"], server=other_server, csrf=token,
                        server_password=secrets[2], password_revision=profile["password_revision"],
                        nickserv_password=secrets[3], nickserv_account="fixture-account",
                        original_nickserv_account=profile["nickserv_account"], nickserv_revision=profile["nickserv_revision"],
                        startup_commands="AWAY :" + secrets[4], startup_revision=profile["startup_revision"])
            edit.pop("tls")
            check(request("POST", "/server/edit", edit, cookie)[0] == 303, "Could not save fixture credentials")
            for rejected, expected, options in ((None, 401, {}), ("__Host-SudaGureumSession=bad", 401, {}),
                                                 (cookie, 403, dict(origin="https://elsewhere.example")),
                                                 (cookie, 403, dict(origin=False)), (cookie, 404, dict(path="/")),
                                                 (cookie, 404, dict(path="/ws?extra=1"))):
                expect_rejected(rejected, expected, **options)
            other_cookie = login(values)
            a = Client("https://127.0.0.1:44444", cookie, context, prior_http_request=True)
            b = Client("https://127.0.0.1:44444", cookie, context)
            independent = Client("https://127.0.0.1:44444", other_cookie, context)
            try:
                a.send_request("one")
                a.send_request("two", fragmented=True)
                a.send_request("unknown", secrets[5])
                catalog = a.result("two")
                check(catalog == dict(a.result("one"), id="two"), "Concurrent request correlation changed results")
                check(a.result("unknown")["error"]["code"] == "unknown_operation", "Missing typed operation error")
                b.send_request("same-account")
                check(b.result("same-account")["data"] == catalog["data"], "Session sockets saw different catalogs")
                found = {(server["key"], channel["id"], channel["name"])
                         for server in catalog["data"]["servers"] for channel in server["channels"]}
                check((values["irc_server_name"], first_channel, "#dev") in found and
                      (other_server, second_channel, "#dev") in found and first_channel != second_channel and
                      int(first_channel) > 2**53, "Discovery lost server/channel identity or JavaScript precision")
                encoded = json.dumps(catalog)
                check(all(secret not in encoded for secret in secrets + [PASSWORD, cookie, "#private-channel", "fixture-account"]),
                      "Private settings escaped the public catalog")
                a.frame(9)
                check(a.receive_frame() == (10, True, b""), "Empty ping was not answered")
                a.frame(10, b"client pong")
                payload = b'{"type":"request","id":"boundary","op":"catalog.list"}'
                a.frame(1, payload + b" " * (65536 - len(payload)))
                check(a.result("boundary")["type"] == "result", "Supported input boundary failed on TLS listener")
                independent.send_request("healthy")
                check(independent.result("healthy")["type"] == "result", "Independent session unavailable")
                for target in (a, b):
                    target.send_request("account", "account.open", params=dict(generation="account"))
                    account = target.result("account")
                    check(account["type"] == "result" and all(secret not in json.dumps(account)
                          for secret in secrets + [PASSWORD, cookie, "#private-channel", "fixture-account"]),
                          "Private settings escaped the account subscription")
                b.send_request("conversation", "conversation.open", params=dict(server=values["irc_server_name"],
                               channel=first_channel, generation="conversation"))
                check(b.result("conversation")["type"] == "result", "Same-socket conversation failed")
                sign_out(cookie)
                expect_closed(a)
                expect_closed(b)
                expect_rejected(cookie, 401)
                independent.send_request("after-logout")
                check(independent.result("after-logout")["type"] == "result", "Logout revoked an independent session")
                check(request(path="/unread", cookie=cookie)[0] == 401, "Logged-out HTTPS still authorized")
            finally:
                a.dispose()
                b.dispose()
                independent.close()
            # Expire both idle sockets without application traffic. Stagger the healthy session.
            expiring = login(values)
            a = Client("https://127.0.0.1:44444", expiring, context)
            b = Client("https://127.0.0.1:44444", expiring, context)
            for target in (a, b):
                target.send_request("account", "account.open", params=dict(generation="expiring"))
                check(target.result("account")["type"] == "result", "Expiring account subscription failed")
            time.sleep(4.5)
            healthy_cookie = login(values)
            healthy = Client("https://127.0.0.1:44444", healthy_cookie, context)
            try:
                expect_closed(a)
                expect_closed(b)
                expect_rejected(expiring, 401)
                check(not signed_in(expiring) and signed_in(healthy_cookie), "Expiry crossed sessions")
                check(request("POST", "/read", dict(csrf="expired", channel=first_channel, displayed="1"), expiring)[0] == 401,
                      "Expired session could mutate")
                healthy.send_request("after-expiry")
                check(healthy.result("after-expiry")["type"] == "result", "Expiry revoked an independent socket")
                # IRC keeps archiving on both networks after transport and session shutdown.
                for network, channel, text in ((first_irc, first_channel, "after WSS logout on A"),
                                                (second_irc, second_channel, "after WSS expiry on B")):
                    with closing(Peer(network, "#dev")) as peer:
                        peer.send(text)
                    eventually(lambda: any(row[-1] == text for row in rows(archive)), "WSS teardown interrupted archive")
            finally:
                healthy.close()
            # Leave an idle socket open during the ordinary process shutdown.
            shutdown_socket = Client("https://127.0.0.1:44444", login(values), context)
            ping(first_irc, first_conn, values["irc_nickname"], "wss-finished")
        expect_closed(shutdown_socket)
        logs = (directory / "last-output.txt").read_text(encoding="utf-8") + "".join(
            path.read_text(encoding="utf-8") for path in (directory / "logs").glob("*"))
        check(all(secret not in logs for secret in secrets + [PASSWORD, cookie, expiring, healthy_cookie]),
              "WSS diagnostics exposed fixture secrets or raw request contents")
    print("PASS: authenticated WSS discovery, two #dev identities, correlation/errors, fragmentation/control frames,")
    print("      input boundary, idle logout/expiry, independent sessions, clean shutdown, secret-free logs and IRC archive")

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-http-") as temporary:
        directory = Path(temporary)
        certificate(directory, "openssl")
        values = config_text(directory, 0, False, "HttpTest", "#http")
        values["http_server_keep_alive_timeout_sec"] = "1"
        irc = MappingIrc()
        values["irc_port"] = str(irc.port)
        try:
            with web_server(args.executable.resolve(), directory, irc, values) as irc_connection:
                with connect() as connection:
                    connection.unwrap().close()
                with ThreadPoolExecutor(max_workers=8) as workers:
                    list(workers.map(lambda _: persistent_client(), range(32)))
                with connect() as connection:
                    with connection.makefile("rb") as stream:
                        connection.sendall(b"GET /login HTTP/1.1\r\nHost: localhost\r\n\r\n")
                        read_response(stream)
                        time.sleep(1.3)
                        check(stream.read(1) == b"", "Idle connection was not closed")
                # A browser may close the TCP connection without a TLS close_notify.
                with connect() as connection:
                    with connection.makefile("rb") as stream:
                        connection.sendall(b"GET /login HTTP/1.1\r\nHost: localhost\r\n\r\n")
                        read_response(stream)
                    raw = socket.socket(fileno=connection.detach())
                    raw.settimeout(5)
                    raw.shutdown(socket.SHUT_WR)
                    while raw.recv(4096):
                        pass
                    raw.close()
                ping(irc, irc_connection, values["irc_nickname"], "http-finished")
            output = (directory / "last-output.txt").read_text(encoding="utf-8")
            warnings = [line for line in output.splitlines() if "[warning]" in line or "[error]" in line]
            check(not warnings, "\n".join(warnings[:12]))
            print("PASS: orderly TLS close, persistent/pipelined HTTPS across workers, idle timeout and browser TCP close")
            with web_server(args.executable.resolve(), directory, irc, values):
                with connect() as connection:
                    connection.sendall(b"POST /login HTTP/1.1\r\nHost: localhost\r\nContent-Length: 50\r\n\r\nshort")
                    connection.unwrap().close()
            output = (directory / "last-output.txt").read_text(encoding="utf-8")
            check("[warning]" in output and "incomplete HTTP request" in output,
                  "A truncated request was not reported")
            print("PASS: TLS closure during an incomplete request remains a warning")
            wss = directory / "wss"
            wss.mkdir()
            websocket_case(args.executable.resolve(), wss, directory)
        finally:
            irc.close()


if __name__ == "__main__":
    main()
