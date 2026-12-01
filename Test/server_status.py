"""Check per-profile connection diagnostics, failure isolation and live browser updates."""

import argparse
from contextlib import closing
import os
from pathlib import Path
import queue
import socket
import ssl
import subprocess
import tempfile
import time
import uuid

from channel_part import state
from channel_routing import response_json
from keyed_join import check_logs, no_keys
from multiple_servers import Network, add_profile, join_dev, send_message
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import Peer, csrf
from stage2_integration import eventually
from stage3_auth import login, request, sign_out
from stage3_history import prepare
from stage3_setup import PASSWORD
from stage5_collection import RecoveryIrc, application
from stage5_reconnect import expect_status, wait_https


class RegistrationIrc(Network):
    def __init__(self):
        self.hold = True
        self.held = queue.Queue()
        self.secret = uuid.uuid4().hex
        super().__init__()

    def send(self, conn, data):
        if data.startswith(b":local 001 "):
            nick = data.split()[2].decode()
            if nick == "DeniedNick":
                super().send(conn, f":local 433 * {nick} :{self.secret}\r\n".encode())
                return
            if self.hold:
                self.held.put((conn, data))
                return
        super().send(conn, data)

    def welcome(self, held):
        super().send(*held)


def edit(cookie, token, key, port, nick, tls=False):
    form = dict(server=key, csrf=token, host="127.0.0.1", port=str(port), nickname=nick)
    if tls:
        form["tls"] = "1"
    check(request("POST", "/server/edit", form, cookie)[0] == 303, "Edit failed")


def diagnostics(executable, directory, certs, browser_channel):
    with closing(RegistrationIrc()) as a, closing(Network()) as b:
        values = prepare(executable, directory, a, certs, "#send")
        original = values["irc_server_name"]
        # Plain IRC ignores this private CA path until the profile is changed to TLS.
        values["irc_ca_file"] = str(directory / "missing-ca.pem")
        archive = Path(values["data_path"]) / "Archive.db"
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            token = csrf(cookie)
            held = a.held.get(timeout=5)
            expect_status(cookie, original, "connecting")
            other = add_profile(cookie, token, b.port, archive)
            expect_status(cookie, other, "stopped")
            checked_control(cookie, token, other, "connect")
            expect_status(cookie, other, "connected")
            channel = join_dev(cookie, token, other, uuid.uuid4().hex)
            state(cookie, channel, "Joined")
            a.hold = False
            a.send(held[0], b":local 451 * :Register before negotiating capabilities\r\n")
            a.send(held[0], b":local 461 * CAP :Not enough parameters\r\n")
            a.welcome(held)
            expect_status(cookie, original, "connected")
            private = join_dev(cookie, token, original, a.secret)
            state(cookie, private, "Joined")
            revoked = login(values)
            sign_out(revoked)
            check(request(path="/unread", cookie=revoked)[0] == 401
                  and request(path="/servers", cookie=revoked)[0] in (303, 401), "Revoked session exposed a profile")
            edit(cookie, token, original, a.port, "DeniedNick")
            a.send(held[0], f"ERROR :Disconnecting ({a.secret})\r\n".encode())
            transient = expect_status(cookie, original, "waiting_to_retry")
            check(transient["connection_diagnostic"], "Transport loss had no diagnostic")
            with closing(Peer(b, "#dev")) as peer:
                outcome = send_message(cookie, token, channel, "B while A recovers")
                eventually(lambda: peer.transcript and response_json(cookie, outcome)["state"] == "sent",
                           "Healthy server stopped sending")
                failure = expect_status(cookie, original, "needs_attention", "nick")
                peer.send("B while A needs attention")
                eventually(lambda: "B while A needs attention" in request(path=f"/history?conversation={channel}", cookie=cookie)[2],
                           "Healthy server stopped collecting")
                attempts = len(a.connections)
                time.sleep(3.4)
                check(len(a.connections) == attempts, "Exhausted nicknames caused an automatic retry")
                no_keys([str(failure), *(request(path=path, cookie=cookie)[2] for path in
                        ("/servers", "/unread", f"/history?conversation={private}", f"/updates?conversation={private}&after=0&revision=0"))],
                        [a.secret])
                check(not response_json(cookie, f"/updates?conversation={channel}&after=0&revision=0")["gaps"],
                      "A failure opened a gap on B")
            if browser_channel:
                env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
                subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser_channel, original, other],
                               env=env, check=True, timeout=50)
            edit(cookie, token, original, a.port, "Collector", tls=True)
        check_logs(directory, [a.secret])
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            expect_status(cookie, original, "needs_attention", "TLS")
            expect_status(cookie, other, "connected")
            check("missing-ca.pem" not in request(path="/servers", cookie=cookie)[2], "Private CA path reached the web")
            state(cookie, channel, "Joined")
        check_logs(directory, [a.secret])
    print("PASS: registration, transient and terminal failures, private diagnostics, independent server and startup")


def browser_transitions(executable, directory, certs, browser_channel):
    directory.mkdir()
    certificate(directory, "openssl")
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(directory / "cert.pem", directory / "key.pem")
    handshakes = []
    tls.set_servername_callback(lambda sock, name, context: handshakes.append(name))
    with closing(RegistrationIrc()) as a, closing(Network()) as b, closing(RecoveryIrc(tls_context=tls)) as untrusted, \
            socket.socket() as offline:
        offline.bind(("127.0.0.1", 0))  # Reserve an endpoint that refuses connections until the browser sees Retry.
        values = prepare(executable, directory, a, certs, "#send")
        values.update(irc_ca_file=str(certs / "cert.pem"), irc_connect_timeout_sec="90")
        key = values["irc_server_name"]
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            token = csrf(cookie)
            other = add_profile(cookie, token, b.port, Path(values["data_path"]) / "Archive.db")
            checked_control(cookie, token, other, "connect")
            b.wait_registered("OtherNick")
            held = a.held.get(timeout=5)
            command = ["node", Path(__file__).with_suffix(".cjs"), browser_channel, key, other, "transitions"]
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
            with subprocess.Popen(command, env=env, stdout=subprocess.PIPE, text=True) as browser:
                try:
                    check(browser.stdout.readline().strip() == "connecting", "Browser missed delayed registration")
                    a.welcome(held)
                    a.wait("Collector", "JOIN :#send")
                    check(browser.stdout.readline().strip() == "connected", "Browser missed registration")
                    edit(cookie, token, key, offline.getsockname()[1], "Collector")
                    held[0].shutdown(socket.SHUT_RDWR)
                    check(browser.stdout.readline().strip() == "waiting", "Browser missed the transient failure")
                    edit(cookie, token, key, untrusted.port, "Collector", tls=True)
                    check(browser.wait(timeout=30) == 0, "Browser missed the certificate failure")
                finally:
                    if browser.poll() is None:
                        browser.kill()
            check(len(handshakes) == 1 and not untrusted.frames, "Expected one rejected TLS handshake before registration")
            check(len(b.connections) == 1 and not b.closed, "The healthy server was interrupted")
    print("PASS: browser follows delayed registration, retry and an untrusted certificate on the affected server")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-server-status-") as temp:
        root = Path(temp)
        certificate(root, "openssl")
        diagnostics(args.executable.resolve(), root, root, args.browser_channel)
        if args.browser_channel:
            browser_transitions(args.executable.resolve(), root / "transitions", root, args.browser_channel)
