"""Exercise ordered per-server startup commands across web edits, authentication and restart."""

import argparse
from contextlib import closing
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
from uuid import uuid4

from channel_part import state
from channel_routing import response_json
from keyed_join import check_logs
from multiple_servers import Network, join_dev
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, web_server
from stage3_history import prepare
from stage5_collection import application
from stage5_reconnect import expect_status, wait_https


def run(executable, directory, channel):
    secret, key, one, two, three = (uuid4().hex for _ in range(5))
    first = ["MODE Collector +i", f"PRIVMSG  #dev :{one}  </textarea> & more  "]
    second = [f"AWAY :{two} working remotely"]
    changed = [f"NOTICE #dev :{three}  back online"]
    with closing(Network()) as a, closing(Network()) as b:
        a.echo = True
        values = prepare(executable, directory, a, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        original = values["irc_server_name"]

        def browser(phase):
            env = dict(os.environ, SUDA_TEST_SESSION=cookie, SUDA_TEST_SECRET=secret,
                       SUDA_COMMANDS_A="\n".join(first), SUDA_COMMANDS_B="\n".join(second),
                       SUDA_COMMANDS_NEW="\n".join(changed))
            subprocess.run(["node", Path(__file__).with_suffix(".cjs"), channel, phase, original, str(b.port)],
                           check=True, env=env, timeout=60)

        def saved(server):
            profiles = response_json(cookie, "/unread?settings=1")["server_names"]
            return next(profile for profile in profiles if profile["key"] == server)

        def edit(text, **extra):
            profile = saved(original)
            fields = dict(profile["settings"], server=original, csrf=token,
                          startup_commands=text, startup_revision=profile["startup_revision"])
            fields.pop("tls")
            fields.update(extra)
            return request("POST", "/server/edit", fields, cookie)

        def commands(network, start):
            return [line for _, line in network.frames[start:]]

        def verify(network, start, expected, targets):
            eventually(lambda: all(target in commands(network, start) for target in targets), "Missing restored JOIN")
            wire = commands(network, start)
            # Use the union to catch commands from another profile or from an obsolete revision.
            check([line for line in wire if line in first + second + changed] == expected, "Wrong startup list or count")
            if expected:
                check(wire.index(expected[-1]) < min(wire.index(target) for target in targets), "JOIN preceded commands")
            check(all(wire.count(target) == 1 for target in targets), "Duplicate automatic JOIN")

        def identify(start):
            identify_line = "PRIVMSG NickServ :IDENTIFY " + secret
            eventually(lambda: identify_line in commands(a, start), "NickServ did not receive IDENTIFY")
            conn = a.connections[-1]
            a.send(conn, b":local 001 Collector :Duplicate welcome\r\n")
            ping(a, conn, "Collector", uuid4().hex)
            wire = commands(a, start)
            check(wire.count(identify_line) == 1 and not any(line in first + changed or line.startswith("JOIN ") for line in wire),
                  "Startup work escaped the NickServ gate")
            ok = b":NickServ NOTICE Collector :You are now identified for Collector.\r\n"
            a.send(conn, ok + ok)
            return conn

        targets_a = ["JOIN :#send", "JOIN #dev :" + key]
        with web_server(executable, directory, a, values):
            cookie = login(values)
            token = csrf(cookie)
            dev = join_dev(cookie, token, original, key)
            state(cookie, dev, "Joined")
            browser("add")
            profiles = response_json(cookie, "/unread?settings=1")["server_names"]
            other = next(p["key"] for p in profiles if p["name"] == "Network B")
            check(saved(original)["startup_commands"] == "\n".join(first), "Wire spacing changed in storage")
            for invalid in ("/join #bad", ":sender NICK x", "123 x", "MODE x\rBAD", "AWAY :bad\x00value", "AWAY :bad\tvalue",
                            "AWAY :" + "é" * 253):
                status, _, page = edit("MODE Collector +i\r\n\r\n" + invalid + "\r\nAWAY :unused", nickname="UncommittedNick")
                check(status == 400 and "line 3" in page and invalid not in page, "Missing line-specific validation")
            check(saved(original)["startup_commands"] == "\n".join(first) and saved(original)["settings"]["nickname"] == "Collector",
                  "An invalid middle line partially changed the profile")
            boundary = "AWAY :" + "é" * 252
            check(edit(boundary)[0] == 303 and saved(original)["startup_commands"] == boundary,
                  "A valid 510-byte UTF-8 command was rejected")
            check(edit("\r\n".join(first))[0] == 303, "Could not restore the original list")
            check(not any(line in first for _, line in a.frames), "Saving a list executed it on the live connection")
            checked_control(cookie, token, other, "connect")
            eventually(lambda: second[0] in commands(b, 0), "B waited for authentication from A")
            b_dev = join_dev(cookie, token, other, key)
            state(cookie, b_dev, "Joined")
            verify(b, 0, second, ["JOIN #dev :" + key])
            checked_control(cookie, token, original, "stop")
            start = len(a.frames)
            checked_control(cookie, token, original, "connect")
            conn = identify(start)
            verify(a, start, first, targets_a)
            a.send(conn, (":local 400 Collector #dev :Rejected " + first[1] + "\r\n").encode())
            ping(a, conn, "Collector", uuid4().hex)
            old_revision = saved(original)["startup_revision"]
            browser("edit")
            check(edit("\r\n".join(first), startup_revision=old_revision)[0] == 303
                  and saved(original)["startup_commands"] == "\n".join(changed), "An untouched stale editor overwrote the new list")
            verify(a, start, first, targets_a)
            check(len(b.connections) == 1, "Editing A interrupted B")
            page = request(path="/history?conversation=" + dev, cookie=cookie)[2]
            check(one not in page, "A startup echo or diagnostic reached channel history")
        check_logs(directory, [one, two, three, secret])

        start_a, start_b = len(a.frames), len(b.frames)
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            token = csrf(cookie)
            identify(start_a)
            verify(a, start_a, changed, targets_a)
            verify(b, start_b, second, ["JOIN #dev :" + key])
            check(edit("\r\n   \r\n", clear_nickserv_password="1", nickserv_revision=saved(original)["nickserv_revision"],
                       nickserv_account="", original_nickserv_account="")[0] == 303, "Could not clear the list")
            check(saved(original)["startup_commands"] == "", "Empty lines survived clearing")
            verify(a, start_a, changed, targets_a)
        check_logs(directory, [one, two, three, secret])
        start_a = len(a.frames)
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            expect_status(cookie, original, "connected")
            verify(a, start_a, [], targets_a)
            check(not any("IDENTIFY" in line for line in commands(a, start_a)), "Cleared authentication still ran")
            with closing(sqlite3.connect(archive)) as db:
                check(db.execute("SELECT count(*) FROM OutgoingSubmission").fetchone() == (0,), "Startup created chat submissions")
                check(not any(marker in str(row) for row in db.execute("SELECT * FROM Log") for marker in (one, two, three)),
                      "Startup text was archived")
        check_logs(directory, [one, two, three, secret])
    print("PASS: two-tab edits, atomic line validation, isolated ordered commands, NickServ and keyed JOIN, restart and clearing")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-startup-commands-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        run(args.executable.resolve(), directory, args.browser_channel)
