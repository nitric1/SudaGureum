"""Exercise same-name channels on two independent IRC networks through HTTPS."""

import argparse
from contextlib import closing, ExitStack
import os
from pathlib import Path
import queue
import sqlite3
import subprocess
import tempfile
import threading
import uuid

from fixture_sql import connect_archive
from channel_join import available, joined_id
from channel_part import part, state
from channel_routing import response_json, submit_to
from channel_topic import set_topic, updates
from channel_unread import acknowledge, row_id
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import Peer, SendingIrc, csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage5_collection import application
from stage5_reconnect import wait_https


class Network(SendingIrc):
    def __init__(self):
        self.hold_feedback = False
        self.feedback = queue.Queue()
        self.welcomed = threading.Event()
        super().__init__()

    def confirm(self, conn, arguments):
        super().confirm(conn, arguments.split(" ", 1)[0])

    def send(self, conn, data):
        if self.hold_feedback and data.startswith(b":local PONG "):
            self.feedback.put((conn, data))
        else:
            super().send(conn, data)
            if data.startswith(b":local 001 "):
                self.welcomed.set()

    def wait_registered(self, nickname):
        check(self.welcomed.wait(5), "Endpoint did not welcome the client")
        ping(self, self.connections[0], nickname, "registration-complete")

    def release(self, held):
        self.hold_feedback = False
        self.send(*held)


def add_profile(cookie, token, port, archive):
    fields = dict(display_name="Network B", host="127.0.0.1", port=str(port), nickname="OtherNick", csrf=token)
    for invalid, expected in ((dict(csrf="wrong"), 403), (dict(port="65536"), 400), (dict(host=""), 400)):
        check(request("POST", "/server/add", dict(fields, **invalid), cookie)[0] == expected,
              "Invalid server form was accepted")
    check(request("POST", "/server/add", fields)[0] == 401, "Signed-out add was accepted")
    status, headers, body = request("POST", "/server/add", fields, cookie)
    check(status == 303 and headers.get("Location") == "/servers", (status, body))
    with closing(connect_archive(archive)) as db:
        (user, key, desired), = db.execute(
            "SELECT userId,serverName,desiredConnection FROM ServerProfile WHERE originalProfile=0 AND host=? AND port=?",
            (fields["host"], port))
        check(desired == 0 and not db.execute(
            "SELECT 1 FROM Conversation WHERE userId=? AND serverName=? AND kind='channel'", (user, key)).fetchone(),
              "New profile was enabled or inherited channels")
    return key


def join_dev(cookie, token, server, key):
    return joined_id(request("POST", "/join", dict(server=server, csrf=token, name="#dev", key=key), cookie))


def send_message(cookie, token, channel, text):
    ident = uuid.uuid4().hex
    check(submit_to(cookie, token, channel, ident, text) in (200, 202), "Message rejected")
    return f"/submission?conversation={channel}&id={ident}"


def unread(cookie):
    return {row["conversation"]: row for row in response_json(cookie, "/unread")["conversations"]}


def two_servers(executable, directory, certs, browser_channel):
    with ExitStack() as stack:
        a = stack.enter_context(closing(Network()))
        b = stack.enter_context(closing(Network()))
        values = prepare(executable, directory, a, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        original = values["irc_server_name"]
        with web_server(executable, directory, a, values):
            cookie = login(values)
            token = csrf(cookie)
            check('action="/server/add"' in request(path="/servers", cookie=cookie)[2], "Missing Add form")
            key_a, key_b = uuid.uuid4().hex, uuid.uuid4().hex
            first = join_dev(cookie, token, original, key_a)
            state(cookie, first, "Joined")
            peer_a = stack.enter_context(closing(Peer(a, "#dev")))
            a.hold_feedback = True
            pending = send_message(cookie, token, first, "before adding B")
            held = a.feedback.get(timeout=5)
            other = add_profile(cookie, token, b.port, archive)
            check(not b.connections and original != other, "New server connected early or reused the original key")
            check(response_json(cookie, pending)["feedback_pending"], "Adding a profile settled a live send")
            a.release(held)
            eventually(lambda: not response_json(cookie, pending)["feedback_pending"], "Missing feedback on A")
            checked_control(cookie, token, other, "connect")
            b.wait_registered("OtherNick")
            check(request("POST", "/join", dict(csrf=token, name="#ambiguous"), cookie)[0] == 400,
                  "Two connected profiles accepted an untargeted JOIN")
            check(not any("#ambiguous" in line for network in (a, b) for _, line in network.frames),
                  "An untargeted JOIN reached IRC")
            second = join_dev(cookie, token, other, key_b)
            state(cookie, second, "Joined")
            check(first != second, "Same-name channels shared an ID")
            check(request("POST", "/join", dict(csrf=token, name="#wrong", server="unknown"), cookie)[0] == 404,
                  "Unknown profile fell back to the original server")
            a.wait("Collector", f"JOIN #dev :{key_a}")
            b.wait("OtherNick", f"JOIN #dev :{key_b}")
            peer_b = stack.enter_context(closing(Peer(b, "#dev")))
            for peer, channel, text in ((peer_a, first, "only on A"), (peer_b, second, "only on B")):
                set_topic(peer, "#dev", text)
                peer.send(text)
                eventually(lambda: text in request(path="/history?conversation=" + channel, cookie=cookie)[2],
                           "Missing message in its channel")
                check(response_json(cookie, updates(channel))["topic"]["text"] == text, "Topic routed incorrectly")
            entries = unread(cookie)
            check(entries[first]["unread"] == entries[second]["unread"] == "1", "Polling missed a server")
            snapshot = response_json(cookie, "/unread?known_through=" + first)
            added_row = next(entry for entry in snapshot["conversations"] if entry["conversation"] == second)
            check("Network B" in added_row["row_html"] and "#dev" in added_row["row_html"], "Missing navigation to B")
            known = response_json(cookie, "/unread?known_servers=2")["server_names"]
            check(len(known) == 2 and all("row_html" not in item and "join_html" not in item for item in known),
                  "Polling regenerated forms for an unchanged server list")
            check(acknowledge(cookie, token, first, row_id(archive, "only on B"))[0] == 400, "Cross-server read accepted")
            check(acknowledge(cookie, token, first, row_id(archive, "only on A"))[0] == 200, "Could not mark A read")
            check(unread(cookie)[second]["unread"] == "1", "Reading A acknowledged B")
            if browser_channel:
                replacement = stack.enter_context(closing(Network()))
                subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser_channel, first, second,
                                other, str(replacement.port)], env=dict(os.environ, SUDA_TEST_SESSION=cookie),
                               check=True, timeout=90)
                eventually(lambda: sum("browser send on B" in line for line in peer_b.transcript) == 1,
                           "The original B peer did not receive exactly one browser send")
                check(not any("browser send on B" in line for line in peer_a.transcript),
                      "The browser send on B reached A")
                b = replacement
                b.wait("OtherNick", f"JOIN #dev :{key_b}")
                peer_b = stack.enter_context(closing(Peer(b, "#dev")))
                check(request(path="/unread", cookie=cookie)[0] == 401, "Browser logout left its session valid")
                peer_a.send("signed out on A")
                peer_b.send("signed out on B")
                for network, nickname in ((a, "Collector"), (b, "OtherNick")):
                    ping(network, network.connections[0], nickname, "signed-out-collection")
                cookie = login(values)
                token = csrf(cookie)
                for channel, own, other_text in ((first, "signed out on A", "signed out on B"),
                                                 (second, "signed out on B", "signed out on A")):
                    history = request(path="/history?conversation=" + channel, cookie=cookie)[2]
                    check(own in history and other_text not in history, "Signed-out collection crossed networks")

            b.hold_feedback = True
            pending = send_message(cookie, token, second, "from B during stop")
            held = b.feedback.get(timeout=5)
            check(request(path=pending.replace("conversation=" + second, "conversation=" + first), cookie=cookie)[0] == 404,
                  "A could read B's submission")
            b_gaps = response_json(cookie, updates(second))["gaps"]
            checked_control(cookie, token, original, "stop")
            check(response_json(cookie, pending)["feedback_pending"], "Stopping A settled B's live send")
            b.release(held)
            eventually(lambda: response_json(cookie, pending)["state"] == "sent"
                       and not response_json(cookie, pending)["feedback_pending"], "B did not finish its send")
            eventually(lambda: any("from B during stop" in line for line in peer_b.transcript), "Peer B missed send")
            check(not any("from B during stop" in line for line in peer_a.transcript)
                  and not any("before adding B" in line for line in peer_b.transcript), "Send crossed networks")
            for channel, missing in ((first, "only on B"), (second, "only on A")):
                page = request(path="/history?conversation=" + channel, cookie=cookie)[2]
                check(missing not in page and key_a not in page and key_b not in page, "Misrouted history or key")
            check(response_json(cookie, updates(first))["gaps"] and response_json(cookie, updates(second))["gaps"] == b_gaps,
                  "Stopping A misplaced a gap")
        a_connections = len(a.connections)
        with b.changed:
            b.frames.clear()
        with application(executable, directory, values):
            wait_https()
            b.wait("OtherNick", f"JOIN #dev :{key_b}")
            cookie = login(values)
            state(cookie, second, "Joined")
            sign_out(cookie)
            peer_b.send("B after sign-out")
            cookie = login(values)
            eventually(lambda: "B after sign-out" in request(path="/history?conversation=" + second, cookie=cookie)[2],
                       "Signed-out collection failed")
            check(len(a.connections) == a_connections, "Stopped A connected on restart")
            token = csrf(cookie)
            stopped = response_json(cookie, updates(first))
            check(stopped["can_leave"] and stopped["leave_label"] == "Leave channel", "Stopped channel had no Leave control")
            check(part(cookie, token, first)[0] == 303, "Could not leave a channel on stopped A")
            state(cookie, first, "Archived")
            with closing(connect_archive(archive)) as db:
                check(not db.execute('SELECT 1 FROM ChannelKey WHERE conversationId=?', (first,)).fetchone(),
                      "Leaving a stopped profile retained the channel key")
            check(len(a.connections) == a_connections and available(cookie, second), "Offline Leave disturbed a connection")
    print("PASS: independent server creation, keyed memberships, peers, history, topics, sends, unread and restart")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-multiple-networks-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        two_servers(args.executable.resolve(), directory, directory, args.browser_channel)
