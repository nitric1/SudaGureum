"""Verify WHOIS output and selected Actions stay visible in long desktop and mobile rosters."""
import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import subprocess
import tempfile

from members_wss import names
from stage1_integration import certificate, check
from stage1_send import selected_conversation
from stage3_auth import login, web_server
from stage3_history import prepare
from whois_wss import WhoisIrc


def run(executable, directory, channel):
    with closing(WhoisIrc()) as irc:
        values = prepare(executable, directory, irc, directory, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            conversation = selected_conversation(cookie)
            names(irc, conn, "#send", [f"Member{index:03}" for index in range(180)])
            artifacts = directory / "screenshots"
            artifacts.mkdir()
            env = dict(os.environ, SUDA_TEST_COOKIE=cookie, SUDA_TEST_CHANNEL=str(conversation), SUDA_TEST_ARTIFACTS=str(artifacts))
            with subprocess.Popen(["node", str(Path(__file__).with_suffix(".cjs")), channel], env=env,
                                  text=True, encoding="utf-8", stdin=subprocess.PIPE, stdout=subprocess.PIPE) as browser:
                try:
                    index = 0
                    for line in browser.stdout:
                        action, nickname = json.loads(line)
                        check(action == "reply", action)
                        current, label, target = irc.query(index)
                        check(not label and target == nickname, "Lookup target changed")
                        recipient = irc.names[current]
                        realname = "visible real name " * 18
                        away = "visible away reason " * 18
                        irc.send(current, (f":local 311 {recipient} {nickname} visible-user visible-host * :{realname}\r\n"
                                           f":local 312 {recipient} {nickname} visible-server :description\r\n"
                                           f":local 330 {recipient} {nickname} visible-account :logged in\r\n"
                                           f":local 301 {recipient} {nickname} :{away}\r\n"
                                           f":local 318 {recipient} {nickname} :End\r\n").encode())
                        index += 1
                        browser.stdin.write("null\n")
                        browser.stdin.flush()
                    check(browser.wait(timeout=15) == 0 and index == 9, "WHOIS visibility browser failed")
                finally:
                    if browser.poll() is None:
                        browser.kill()
    print("PASS: visible growing WHOIS and retained Actions focus through actual desktop and mobile drawers")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    args = parser.parse_args()
    executable = args.executable.resolve()
    check(executable == Path(r"N:\AppN\SudaGureum\x64\Release\SudaGureum.exe"), "Use the canonical Windows service path")
    with tempfile.TemporaryDirectory(prefix="suda-whois-visibility-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        run(executable, directory, args.browser_channel)
