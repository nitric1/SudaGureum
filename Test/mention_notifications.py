"""Verify native browser mention notifications with two temporary IRC networks."""

import argparse
from contextlib import ExitStack, closing
import json
import os
from pathlib import Path
import sqlite3
import ssl
import subprocess
import tempfile

from account_wss import account_open
from channel_part import state
from channel_unread import acknowledge, row_id
from multiple_servers import Network, add_profile, join_dev
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import Peer, csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD
from wss_client import Client


def notification_case(executable, directory, browser_channel):
    with ExitStack() as stack:
        networks = [stack.enter_context(closing(Network())) for _ in range(2)]
        values = prepare(executable, directory, networks[0], directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        stack.enter_context(web_server(executable, directory, networks[0], values))
        cookie = login(values)
        token = csrf(cookie)
        other = add_profile(cookie, token, networks[1].port, archive)
        checked_control(cookie, token, other, "connect")
        networks[1].wait_registered("OtherNick")
        servers = [values["irc_server_name"], other]
        channels = [join_dev(cookie, token, server, "") for server in servers]
        for channel in channels:
            state(cookie, channel, "Joined")
        peers = [stack.enter_context(closing(Peer(network, "#dev"))) for network in networks]
        # Every subsequent real IRC message has an ID above JavaScript's exact-number limit.
        with closing(sqlite3.connect(archive)) as db, db:
            db.execute("INSERT INTO Log(idx,userId,serverName,channel,logTime,nickname,logType,message)"
                       " VALUES(?, 'foreign-account', 'private', '#private', 1, 'Peer', 5, 'foreign')", (2**53 + 31,))

        def send(index, prefix, count):
            nickname = ("Collector", "OtherNick")[index]
            for number in range(count):
                peers[index].send(f"{nickname}: {prefix} {number}")
            ping(networks[index], networks[index].connections[0], nickname, prefix)
            text = f"{nickname}: {prefix} {count - 1}"
            eventually(lambda: row_id(archive, text), "Mention was not archived")
            return [row_id(archive, f"{nickname}: {prefix} {number}") for number in range(count)]

        historical = send(1, "historic", 65)
        with closing(Client("https://127.0.0.1:44444", cookie, ssl._create_unverified_context())) as client:
            snapshot = account_open(client)
            check(snapshot["state"]["mention_through"] == historical[-1], snapshot)
            client.send_request("baseline", "mentions.since", params={})
            baseline = client.result("baseline")["data"]
            check(baseline == dict(through=historical[-1], more=False, entries=[]), baseline)
            after, collected = "0", []
            while True:
                client.send_request("page", "mentions.since", params=dict(after=after))
                page = client.result("page")["data"]
                check(len(page["entries"]) <= 50, page)
                check(all(item["channel"] == channels[1] and item["server"] == other for item in page["entries"]), page)
                collected.extend(item["message"] for item in page["entries"])
                after = page["through"]
                if not page["more"]:
                    break
            check(collected == historical and after == historical[-1], "Ascending mention recovery lost or exposed entries")
            for invalid in ({"after": -1}, {"after": "-1"}, {"after": "9223372036854775808"}, {"unexpected": "0"}):
                client.send_request("invalid", "mentions.since", params=invalid)
                check(client.result("invalid")["error"]["code"] == "invalid_request", invalid)
        command = ["node", Path(__file__).with_suffix(".cjs"), browser_channel, *channels, historical[50]]
        env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
        with subprocess.Popen(command, stdout=subprocess.PIPE, stdin=subprocess.PIPE, text=True, env=env) as browser:
            try:
                for line in browser.stdout:
                    if not line.startswith('{"send":'):
                        print(line, end="")
                        continue
                    action = json.loads(line)
                    ids = send(action["send"], action["prefix"], action.get("count", 1))
                    if action.get("acknowledge"):
                        check(acknowledge(cookie, token, channels[action["send"]], ids[-1])[0] == 200,
                              "Independent client could not acknowledge a new mention")
                        check(action["prefix"] not in request(path="/mentions", cookie=cookie)[2],
                              "Ordinary unread mention list retained an acknowledged message")
                    browser.stdin.write(json.dumps(ids) + "\n")
                    browser.stdin.flush()
                check(browser.wait(timeout=15) == 0, "Browser notification verification failed")
            finally:
                if browser.poll() is None:
                    browser.kill()
        with closing(sqlite3.connect(archive)) as db:
            check(db.execute("SELECT COUNT(*) FROM Log WHERE message LIKE '%all-closed%'").fetchone()[0] == 3,
                  "Closing every browser tab interrupted IRC collection")
    print("PASS: bounded authenticated mention recovery and native Chrome notification coordination")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-notifications-") as temporary:
        directory = Path(temporary)
        certificate(directory, "openssl")
        notification_case(args.executable.resolve(), directory, args.browser_channel)
