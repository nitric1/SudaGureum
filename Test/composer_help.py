"""Check contextual composer help with an isolated local IRC and HTTPS fixture."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile

from composer_commands import CommandIrc
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import csrf
from stage3_auth import login, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


def browser_case(executable, directory, browser_channel):
    with closing(CommandIrc()) as irc:
        values = prepare(executable, directory, irc, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as connection:
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
            command = ["node", str(Path(__file__).with_suffix(".cjs")), browser_channel]
            with subprocess.Popen(command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True, encoding="utf-8") as browser:
                try:
                    for line in browser.stdout:
                        operation, *args = json.loads(line)
                        if operation == "snapshot":
                            with irc.changed:
                                frames = [frame for _, frame in irc.frames if not frame.startswith(("PING ", "PONG "))]
                            with closing(sqlite3.connect(archive)) as db:
                                counts = [db.execute(f"SELECT count(*) FROM {table}").fetchone()[0]
                                          for table in ("Log", "OutgoingSubmission")]
                            result = {"frames": frames, "archive_counts": counts}
                        elif operation == "part-revision-batch":
                            topic, = args
                            irc.send(connection, f":Alpha!test@localhost TOPIC #send :{topic}\r\n".encode())
                            result = None
                        elif operation == "stop":
                            cookie = login(values)
                            checked_control(cookie, csrf(cookie), values["irc_server_name"], "stop")
                            result = None
                        else:
                            raise AssertionError(operation)
                        browser.stdin.write(json.dumps(result) + "\n")
                        browser.stdin.flush()
                    check(browser.wait(timeout=15) == 0, "Composer help browser checks failed")
                finally:
                    if browser.poll() is None:
                        browser.kill()
                        browser.wait()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-composer-help-") as temp:
        directory = Path(temp)
        certificate(directory, args.openssl)
        browser_case(args.executable.resolve(), directory, args.browser_channel)
    print("PASS: composer help reference, keyboard, validation, offline views, pending recovery and no send effects")
