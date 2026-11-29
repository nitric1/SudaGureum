"""Check per-profile connection diagnostics, failure isolation and live browser updates."""

import argparse
from contextlib import closing
import os
from pathlib import Path
import queue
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
from stage5_collection import application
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
                eventually(lambda: "B while A needs attention" in request(path=f"/history?channel={channel}", cookie=cookie)[2],
                           "Healthy server stopped collecting")
                attempts = len(a.connections)
                time.sleep(3.4)
                check(len(a.connections) == attempts, "Exhausted nicknames caused an automatic retry")
                no_keys([str(failure), *(request(path=path, cookie=cookie)[2] for path in
                        ("/servers", "/unread", f"/history?channel={private}", f"/updates?channel={private}&after=0&revision=0"))],
                        [a.secret])
                check(not response_json(cookie, f"/updates?channel={channel}&after=0&revision=0")["gaps"],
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


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-server-status-") as temp:
        root = Path(temp)
        certificate(root, "openssl")
        diagnostics(args.executable.resolve(), root, root, args.browser_channel)
