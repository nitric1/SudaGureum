"""Exercise nickname completion on the native browser page with a disposable IRC roster."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

from stage1_integration import certificate, check
from stage1_send import SendingIrc
from stage2_integration import eventually, ping
from stage3_auth import web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


class CompletionIrc(SendingIrc):
    def __init__(self):
        self.alpine = "Alpine"
        super().__init__()

    def confirm(self, conn, channel):
        super().confirm(conn, channel)
        if self.names[conn] == "Collector":
            members = "Collector Alpha Alpine @Beta [Nick]^ Rfc^ 한별"
            self.send(conn, (f":local 353 Collector = {channel} :{members}\r\n"
                             f":local 366 Collector {channel} :End of NAMES\r\n").encode())

    def update(self, conn, command, args):
        if command == "mapping":
            self.send(conn, f":local 005 Collector CASEMAPPING={args[0]} :options\r\n".encode())
        elif command == "depart":
            self.send(conn, f":{self.alpine}!test@local PART #send :gone\r\n".encode())
            self.alpine = None
        elif command == "rename":
            self.send(conn, b":Alpine!test@local NICK :Elsewhere\r\n")
            self.alpine = "Elsewhere"
        elif command == "restore":
            if self.alpine:
                self.send(conn, f":{self.alpine}!test@local PART #send :reset\r\n".encode())
            self.send(conn, b":Alpine!test@local JOIN :#send\r\n")
            self.alpine = "Alpine"
        elif command == "replace":
            self.send(conn, b":RosterRefresh!test@local JOIN :#send\r\n"
                            b":RosterRefresh!test@local PART #send :refresh\r\n")
        else:
            raise AssertionError(command)
        ping(self, conn, "Collector", "completion-" + command)


def run(args, directory):
    irc = CompletionIrc()
    try:
        values = prepare(args.executable.resolve(), directory, irc, directory, "#send")
        with web_server(args.executable.resolve(), directory, irc, values) as conn:
            script = Path(__file__).with_suffix(".cjs")
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
            with subprocess.Popen(["node", str(script), args.browser_channel], env=env,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True, encoding="utf-8") as process:
                try:
                    for line in process.stdout:
                        command, *arguments = json.loads(line)
                        if command == "sends":
                            result = len([line for nick, line in irc.wire_messages() if nick == "Collector"])
                        elif command == "receipt":
                            expected = "PRIVMSG #send :" + arguments[0]
                            eventually(lambda: any(nick == "Collector" and line == expected
                                                   for nick, line in irc.wire_messages()), "Missing intentional send")
                            result = sum(nick == "Collector" and line == expected for nick, line in irc.wire_messages())
                        else:
                            irc.update(conn, command, arguments)
                            result = None
                        process.stdin.write(json.dumps(result) + "\n")
                        process.stdin.flush()
                    check(process.wait(timeout=10) == 0, "Nickname completion browser case failed")
                    check(irc.wire_messages() == [("Collector", "PRIVMSG #send :Al"),
                                                  ("Collector", "PRIVMSG #send :Alx")],
                          "Unexpected IRC send beyond the two intentional submissions")
                finally:
                    if process.poll() is None:
                        process.kill()
    finally:
        irc.close()
    print("PASS: native roster completion, exact caret and draft persistence; only intentional IRC sends")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-nickname-completion-") as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        run(args, root)
