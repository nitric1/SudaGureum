"""Verify composer notices and eligibility using the unchanged service, local IRC and Chrome."""
import argparse
from contextlib import closing
import json
import os
import socket
from pathlib import Path
import subprocess
import tempfile

from channel_join import join, joined_id
from channel_part import part
from server_connections import ControlIrc, checked_control
from stage1_integration import check, certificate
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


class StateIrc(ControlIrc):
    def __init__(self):
        self.welcome = None
        super().__init__()
        self.auto_pong = True

    def send(self, conn, data):
        if self.hold_registration and data.startswith(b":local 001 "):
            self.welcome = (conn, data)
        super().send(conn, data)

    def confirm(self, conn, arguments):
        if arguments.split(" ", 1)[0] == "#refused":
            self.send(conn, b":local 475 Collector #refused :Bad channel key (fixture)\r\n")
            return
        super().confirm(conn, arguments)
        channel = arguments.split(" ", 1)[0]
        nickname = self.names[conn]
        self.send(conn, (f':local 353 {nickname} = {channel} :{nickname} Peer\r\n'
                         f':local 366 {nickname} {channel} :End\r\n').encode())

    def release_registration(self):
        eventually(lambda: self.welcome is not None, "No held IRC welcome", timeout=20)
        self.hold_registration = False
        self.send(*self.welcome)
        self.welcome = None


def run(executable, directory, channel):
    with closing(StateIrc()) as irc:
        values = prepare(executable, directory, irc, directory, "#send")
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            token = csrf(cookie)
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
            command = ["node", str(Path(__file__).with_suffix(".cjs")), channel]
            with subprocess.Popen(command, env=env, text=True, encoding="utf-8", stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE) as browser:
                try:
                    for line in browser.stdout:
                        name, *args = json.loads(line)
                        result = None
                        if name == "checkpoint":
                            conn = irc.connections[-1]
                            ping(irc, conn, "Collector", "web-only-outage")
                            result = {"connections": len(irc.connections), "messages": len(irc.wire_messages())}
                        elif name == "cycle-irc":
                            irc.hold_registration = True
                            irc.welcome = None
                            irc.connections[-1].shutdown(socket.SHUT_RDWR)
                        elif name == "part":
                            check(part(cookie, token, args[0])[0] == 303, "Part failed")
                            eventually(lambda: "#send" in irc.targets("PART"), "PART was not dispatched")
                            irc.confirm_part(irc.connections[-1], "#send")
                        elif name == "server":
                            server, action = args
                            if action == "connect":
                                irc.hold_registration = True
                            checked_control(cookie, token, server, action)
                        elif name == "release-registration":
                            irc.release_registration()
                        elif name == "join-refused":
                            result = joined_id(join(cookie, token, "#refused"))
                        else:
                            raise AssertionError(name)
                        browser.stdin.write(json.dumps(result) + "\n")
                        browser.stdin.flush()
                    check(browser.wait(timeout=15) == 0, "Composer browser failed")
                finally:
                    if browser.poll() is None:
                        browser.kill()
    print("PASS: composer healthy/left/stopped/connecting/refused, native rejoin focus, WSS-only outage and no send replay")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    executable = args.executable.resolve()
    check(executable == Path(r"N:\AppN\SudaGureum\x64\Release\SudaGureum.exe"), "Use the canonical Windows service path")
    with tempfile.TemporaryDirectory(prefix="suda-composer-state-") as temp:
        directory = Path(temp)
        certificate(directory, args.openssl)
        run(executable, directory, args.browser_channel)
