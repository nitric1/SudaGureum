"""Verify server passwords through Chrome, verified TLS registration and restart."""

import argparse
from contextlib import closing
import os
from pathlib import Path
import ssl
import subprocess
import tempfile
from unittest.mock import patch
from uuid import uuid4

from channel_routing import response_json
from keyed_join import check_logs, no_keys
from multiple_servers import Network
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage5_reconnect import expect_status


class PasswordNetwork(Network):
    def __init__(self, correct):
        self.expected = correct
        self.registrations = []
        self.frame_start = 0
        self.on_refusal = None
        super().__init__()

    def send(self, conn, data):
        if data.startswith(b":local 001 "):
            commands = [line for _, line in self.frames[self.frame_start:]]
            self.frame_start = len(self.frames)
            self.registrations.append(commands)
            supplied = [line[6:] for line in commands if line.startswith("PASS :")]
            if supplied != ([self.expected] if self.expected else []):
                super().send(conn, (":local 464 * :Password refused " + " ".join(supplied) + "\r\n").encode())
                self.on_refusal()
                return
        super().send(conn, data)


def run(executable, directory, channel):
    wrong, correct = uuid4().hex, ":space " + uuid4().hex
    with closing(Network()) as healthy, closing(PasswordNetwork(correct)) as protected:
        protected.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        protected.context.load_cert_chain(directory / "cert.pem", directory / "key.pem")
        values = prepare(executable, directory, healthy, directory, "#send")

        def browser(cookie, phase):
            env = dict(os.environ, SUDA_TEST_SESSION=cookie, SUDA_TEST_WRONG=wrong, SUDA_TEST_CORRECT=correct)
            subprocess.run(["node", Path(__file__).with_suffix(".cjs"), channel, str(protected.port), phase],
                           env=env, check=True, timeout=60)

        with patch.dict(os.environ, SSL_CERT_FILE=str(directory / "cert.pem")):
            with web_server(executable, directory, healthy, values) as conn:
                cookie = login(values)
                protected.on_refusal = lambda: healthy.send(conn, b":Peer!p@local PRIVMSG #send :during password refusal\r\n")
                browser(cookie, "set")
                check("during password refusal" in request(path="/history", cookie=cookie)[2],
                      "Healthy channel stopped collecting during password refusal")
                profiles = response_json(cookie, "/unread?settings=1")["server_names"]
                saved = next(p for p in profiles if p["name"] == "Protected")
                check(saved["password_set"] and saved["password_revision"], "Missing password status")
                fields = dict(csrf=csrf(cookie), server=saved["key"], host="localhost", port=str(protected.port),
                              nickname="UpdatedBot", tls="1", password_revision="stale")
                removal = dict(fields, clear_password="1", password_revision=saved["password_revision"])
                revoked = login(values)
                revoked_token = csrf(revoked)
                sign_out(revoked)
                check(request("POST", "/server/edit", dict(removal, csrf=revoked_token), revoked)[0] == 401,
                      "Revoked session could remove a password")
                check(request("POST", "/server/edit", dict(removal, csrf="expired"), cookie)[0] == 403,
                      "Invalid CSRF token could remove a password")
                for invalid in (dict(server_password="x\r\ny"), dict(server_password="x" * 505),
                                dict(server_password="two", clear_password="1")):
                    status = request("POST", "/server/edit", dict(fields, **invalid,
                                     password_revision=saved["password_revision"]), cookie)[0]
                    check(status == 400, "Invalid password edit accepted")
                check(request("POST", "/server/edit", dict(fields, server_password=""), cookie)[0] == 303,
                      "Stale unrelated edit failed")
                no_keys([request(path=path, cookie=cookie)[2] for path in
                         ("/servers", "/unread?settings=1", "/history")], [wrong, correct])
                ping(healthy, conn, "Collector", "healthy-after-password-retry")
                check(len(healthy.connections) == 1 and not any(line.startswith("PASS ") for _, line in healthy.frames),
                      "Password leaked to the healthy connection or interrupted it")
            check_logs(directory, [wrong, correct])
            with web_server(executable, directory, healthy, values):
                protected.wait("UpdatedBot", "NICK :UpdatedBot")
                browser(login(values), "clear")
            check_logs(directory, [wrong, correct])
            protected.expected = None
            with web_server(executable, directory, healthy, values):
                eventually(lambda: len(protected.registrations) == 4, "Missing password-free registration after restart")
                cookie = login(values)
                expect_status(cookie, fields["server"], "connected")
                saved = next(p for p in response_json(cookie, "/unread?settings=1")["server_names"]
                             if p["name"] == "Protected")
                check(not saved["password_set"], "Removal did not persist")
            check_logs(directory, [wrong, correct])

        check(len(protected.registrations) == 4, "Unexpected number of registration attempts")
        for commands, expected in zip(protected.registrations, [wrong, correct, correct, None]):
            passes = [line for line in commands if line.startswith("PASS ")]
            check(passes == (["PASS :" + expected] if expected else []), "Unexpected password or PASS count")
            if passes:
                order = [line.split(" ", 1)[0] for line in commands]
                check(order.index("PASS") < min(order.index("USER"), order.index("NICK")), "PASS followed registration")
    print("PASS: encrypted registration order, isolated refusal and Retry, stale edits, removal, restart and secret handling")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-server-password-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        run(args.executable.resolve(), directory, args.browser_channel)
