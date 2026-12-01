"""Verify per-channel topic replies and freshness using a disposable archive and loopback IRC."""

import argparse
from contextlib import closing
import os
from pathlib import Path
import subprocess
import tempfile

from channel_join import JoinIrc, join, joined_id
from channel_part import part, state
from channel_routing import response_json
from stage1_integration import certificate, check
from stage1_send import Peer, csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


def updates(channel):
    return f"/updates?after=0&revision=0&conversation={channel}"


def expect_topic(cookie, channel, freshness, value):
    result = response_json(cookie, updates(channel))
    topic = result["topic"]
    check((topic["state"], topic["text"]) == (freshness, value), (channel, topic, freshness, value))
    check(result["cursor"] == "0" and not result["messages"], "Topic appeared in message history")


def frame(irc, conn, line, barrier):
    irc.send(conn, (line + "\r\n").encode())
    ping(irc, conn, "Collector", barrier)


def initial_case(executable, directory, certs):
    irc = JoinIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            first = joined_id(join(cookie, token, "#send"))
            second = joined_id(join(cookie, token, "#two"))
            state(cookie, second, "Joined")
            expect_topic(cookie, first, "waiting", None)
            expect_topic(cookie, second, "waiting", None)
            path = "/history?conversation=" + first
            check("Waiting for topic from IRC." in request(path=path, cookie=cookie)[2], "Missing initial topic state")
            check(request(path=updates(first))[0] == 401, "Anonymous topic access")

            frame(irc, conn, ":local 332 Collector #SEND :<b>채널 & topic</b>", "first-topic")
            expect_topic(cookie, first, "current", "<b>채널 & topic</b>")
            page = request(path=path, cookie=cookie)[2]
            check("&lt;b&gt;채널 &amp; topic&lt;/b&gt;" in page and "<b>채널" not in page, "Unsafe initial rendering")
            frame(irc, conn, ":local 366 Collector #send :End of names", "known-topic")
            for i in range(2):
                frame(irc, conn, ":local 366 Collector #two :End of names", f"end-names-{i}")
            with irc.changed:
                queries = [line.split()[1].lstrip(":").lower() for nick, line in irc.frames
                           if nick == "Collector" and line.startswith("TOPIC ")]
            check(queries == ["#two"], ("Incorrect initial topic queries", queries))
            frame(irc, conn, ":local 331 Collector #two :No topic is set", "empty-topic")
            expect_topic(cookie, second, "current", "")

            joined_id(part(cookie, token, second))
            frame(irc, conn, ":local 332 Collector #two :late during departure", "departing")
            expect_topic(cookie, second, "last_known", "")
            frame(irc, conn, ":Collector!p@local PART #two", "archived")
            state(cookie, second, "Archived")
            expect_topic(cookie, first, "current", "<b>채널 & topic</b>")
            irc.held.add("#two")
            joined_id(join(cookie, token, "#two"))
            frame(irc, conn, ":local 332 Collector #two :before own JOIN", "still-joining")
            expect_topic(cookie, second, "last_known", "")
            frame(irc, conn, ":Collector!p@local JOIN :#two", "joined-again")
            expect_topic(cookie, second, "last_known", "")
            frame(irc, conn, ":local 332 Collector #two :second topic", "confirmed-again")
            expect_topic(cookie, second, "current", "second topic")

            irc.held.add("#send")
            irc.send(conn, b"ERROR :reconnect\r\n")
            eventually(lambda: len(irc.connections) >= 2 and irc.joins().count("#send") >= 2,
                       "Missing reconnect JOIN", timeout=12)
            conn = irc.connections[-1]
            expect_topic(cookie, first, "last_known", "<b>채널 & topic</b>")
            expect_topic(cookie, second, "last_known", "second topic")
            frame(irc, conn, ":Collector!p@local JOIN :#send", "new-connection")
            expect_topic(cookie, first, "last_known", "<b>채널 & topic</b>")
            frame(irc, conn, ":local 332 Collector #send :changed while offline", "fresh-value")
            expect_topic(cookie, first, "current", "changed while offline")
            expect_topic(cookie, second, "last_known", "second topic")
        irc.held.clear()
        with web_server(executable, directory, irc, values):
            expect_topic(login(values), first, "waiting", None)
    finally:
        irc.close()
    print("PASS: initial topic, empty reply, one fallback query, safe rendering, PART, reconnect and fresh process")


def set_topic(peer, channel, text):
    command = f"TOPIC {channel} :{text}"
    peer.conn.sendall((command + "\r\n").encode())
    peer.irc.wait("Peer", command)


def change_case(executable, directory, certs):
    irc = JoinIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            first = joined_id(join(cookie, token, "#send"))
            second = joined_id(join(cookie, token, "#two"))
            state(cookie, second, "Joined")
            frame(irc, conn, ":local 332 Collector #send :First channel", "original")
            with closing(Peer(irc, "#two")) as peer:
                set_topic(peer, "#TWO", "news <b>& 오늘")
                eventually(lambda: response_json(cookie, updates(second))["topic"]["text"] == "news <b>& 오늘",
                           "Peer's TOPIC did not reach the web")
                expect_topic(cookie, second, "current", "news <b>& 오늘")
                frame(irc, conn, ":Peer!p@local TOPIC #two", "query-does-not-clear")
                expect_topic(cookie, second, "current", "news <b>& 오늘")
                expect_topic(cookie, first, "current", "First channel")
                set_topic(peer, "#two", "")
                eventually(lambda: response_json(cookie, updates(second))["topic"]["text"] == "", "Topic was not cleared")
                expect_topic(cookie, second, "current", "")

                # Leave time for a peer to change the topic before the collector rejoins.
                irc.held.add("#two")
                irc.send(conn, b"ERROR :disconnected\r\n")
                eventually(lambda: conn in irc.closed, "Old connection still open")
                set_topic(peer, "#two", "Changed in our absence")
                eventually(lambda: irc.joins().count("#two") >= 2, "Missing reconnect JOIN", timeout=12)
                conn = irc.connections[-1]
                frame(irc, conn, ":Collector!p@local JOIN :#two", "rejoined")
                expect_topic(cookie, second, "last_known", "")
                frame(irc, conn, ":local 366 Collector #two :End of names", "get-current-topic")
                eventually(lambda: response_json(cookie, updates(second))["topic"]["state"] == "current",
                           "Server's reply did not replace the retained topic")
                expect_topic(cookie, second, "current", "Changed in our absence")
                expect_topic(cookie, first, "last_known", "First channel")
                joined_id(part(cookie, token, second))
                frame(irc, conn, ":Peer!p@local TOPIC #two :late while leaving", "stale-change")
                expect_topic(cookie, second, "last_known", "Changed in our absence")
    finally:
        irc.close()
    print("PASS: independent peer sets and clears topics, same message cursor, refreshed topic after reconnect")


class TopicReviewIrc(JoinIrc):
    def __init__(self):
        self.review_hold = False
        self.review_packets = []
        super().__init__()

    def send(self, connection, data):
        if self.review_hold and self.names.get(connection) == "Collector" and (
                data.startswith(b":local PONG ") or data.startswith(b":Collector!test@localhost TOPIC ") or
                data.startswith(b":Collector!test@localhost PRIVMSG #two :interleaved chat")):
            self.review_packets.append((connection, data))
            return
        super().send(connection, data)


def browser_case(executable, directory, certs, browser_channel):
    irc = TopicReviewIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            second = joined_id(join(cookie, csrf(cookie), "#two"))
            state(cookie, second, "Joined")
            frame(irc, conn, ":local 332 Collector #two :Second channel", "second-channel")
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
            command_line = ["node", Path(__file__).with_suffix(".cjs"), browser_channel]
            with closing(Peer(irc, "#two")) as peer, subprocess.Popen(command_line,
                                  env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as browser:
                try:
                    for command in browser.stdout:
                        if command.strip() == "initial topic":
                            frame(irc, conn, ":local 332 Collector #send :<em>literal & topic</em>", "browser-initial")
                        elif command.strip() == "change topic":
                            set_topic(peer, "#two", "<strong>live & literal</strong>")
                        elif command.strip() == "clear topic":
                            set_topic(peer, "#two", "")
                        elif command.strip() == "controls hold":
                            irc.review_saved_topics = dict(irc.topics)
                            irc.review_hold = True
                            browser.stdin.write("true\n"); browser.stdin.flush()
                        elif command.strip() == "controls holding":
                            eventually(lambda: any(b" TOPIC " in packet for _, packet in irc.review_packets), "Topic was not held")
                            browser.stdin.write("true\n"); browser.stdin.flush()
                        elif command.strip() == "controls inject":
                            irc.review_packets = [(connection, packet) for connection, packet in irc.review_packets if b" TOPIC " not in packet]
                            irc.topics = irc.review_saved_topics
                            frame(irc, conn, ":local 482 Collector #two :Topic privilege refusal", "review-482")
                            eventually(lambda: any(packet.startswith(b":local PONG ") for _, packet in irc.review_packets), "Serialized chat was not released")
                            browser.stdin.write("true\n"); browser.stdin.flush()
                        elif command.strip() == "controls release":
                            irc.review_hold = False
                            for connection, packet in irc.review_packets:
                                irc.send(connection, packet)
                            irc.review_packets.clear()
                            browser.stdin.write("true\n"); browser.stdin.flush()
                        elif command.strip() == "controls frames":
                            import json
                            ping(irc, conn, "Collector", "browser-controls-fence")
                            with irc.changed:
                                frames = [line for nick, line in irc.frames if nick == "Collector" and line.startswith("TOPIC ")]
                            browser.stdin.write(json.dumps(frames) + "\n")
                            browser.stdin.flush()
                    check(browser.wait(timeout=10) == 0, "Browser topic scenario failed")
                finally:
                    if browser.poll() is None:
                        browser.kill()
    finally:
        irc.close()
    print("PASS: Chrome initial topic, safe live changes, clearing and stale delivery after navigation")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel", help="Exercise the topic display in the named Chromium channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-topic-") as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        directory = root / "initial"
        directory.mkdir()
        initial_case(args.executable.resolve(), directory, root)
        directory = root / "changes"
        directory.mkdir()
        change_case(args.executable.resolve(), directory, root)
        from topic_controls import run as control_case
        for labels, auto_names in ((False, True), (True, True), (False, False)):
            directory = root / ("controls-" + str(labels) + "-" + str(auto_names))
            directory.mkdir()
            control_case(args.executable.resolve(), directory, root, labels, auto_names)
        from topic_controls import chat_isolation_case
        directory = root / "interleaved-feedback"
        directory.mkdir()
        chat_isolation_case(args.executable.resolve(), directory, root)
        if args.browser_channel:
            directory = root / "browser"
            directory.mkdir()
            browser_case(args.executable.resolve(), directory, root, args.browser_channel)
