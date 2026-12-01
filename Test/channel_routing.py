"""Verify selected-channel history, send outcomes and isolation on one IRC connection."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import tempfile
import uuid

from fixture_sql import connect_archive, seed_channel, seed_gap, seed_log, seed_logs
from stage1_integration import certificate, check
from stage1_send import Peer, SendingIrc, csrf, selected_conversation
from stage2_integration import eventually, ping
from stage2_outcomes import FeedbackIrc
from stage3_auth import login, request, sign_out, web_server
from stage3_history import MessageTable, prepare
from stage3_setup import PASSWORD


def response_json(cookie, path):
    status, headers, body = request(path=path, cookie=cookie)
    check(status == 200 and headers.get("Cache-Control") == "no-store", (status, body))
    return json.loads(body)


def submit_to(cookie, token, channel, submission, text):
    form = {"csrf": token, "id": submission, "text": text}
    form["conversation"] = selected_conversation(cookie) if channel is None else str(channel)
    return request("POST", "/send", form, cookie)[0]


def check_messages(cookie, path, expected):
    status, _, page = request(path=path, cookie=cookie)
    check(status == 200, (path, status))
    actual = [row[2] for row in MessageTable(page).rows]
    check(actual == expected, (path, expected, actual))
    return page


def seed_channels(archive, values):
    owner, server = values["user_id"], values["irc_server_name"]
    with closing(connect_archive(archive)) as db, db:
        first = db.execute("SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='channel'",
                           (owner, server)).fetchone()[0]
        ids = []
        # Keep the secondary ID above the exact JavaScript integer range.
        # Foreign-server rows belong to another account, with a valid saved profile.
        for offset, (user, network, channel, desired) in enumerate((
                (owner, server, "#other", 1), (owner, server, "#left", 0),
                ("unrelated", server, "#private-user", 1), ("unrelated", "elsewhere", "#private-server", 1))):
            idx = 2**53 + 1 + offset
            seed_channel(db, user, network, channel, desired, idx)
            ids.append(idx)
        for channel in ("#send", "#other", "#left"):
            seed_log(db, None, owner, server, channel, 1, 'Peer', 5, 'history ' + channel, 1, 0)
    return first, *ids


def routing_case(executable, directory, certs):
    irc = FeedbackIrc(labels=True)
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values):
            pass
        first, other, left, foreign_user, foreign_server = seed_channels(archive, values)
        with web_server(executable, directory, irc, values) as conn:
            irc.wait("Collector", "JOIN :#other")
            ping(irc, conn, "Collector", "two-channels")
            cookie = login(values)
            token = csrf(cookie)
            identifier = uuid.uuid4().hex
            check_messages(cookie, "/history", ["history #send"])
            check_messages(cookie, f"/history?conversation={other}", ["history #other"])
            check_messages(cookie, f"/history?CONVERSATION={other}", ["history #other"])
            check_messages(cookie, f"/history?conversation={left}", ["history #left"])
            check(not response_json(cookie, f"/send-availability?conversation={left}")["available"], "Left channel writable")
            status, _, listing = request(path="/channels", cookie=cookie)
            check(status == 200 and "#private" not in listing, "List leaked unrelated channel")
            for channel in (first, other, left):
                check(f'href="/history?conversation={channel}"' in listing, "Missing channel link")
            snapshot = response_json(cookie, "/unread")
            history = request(path=f"/history?conversation={other}", cookie=cookie)[2]
            compact = lambda text: re.sub(r">\s+<", "><", text).strip()
            for row in snapshot["conversations"]:
                if int(row["conversation"]) not in (first, other, left):
                    check("row_html" not in row, "Unknown server received a rendered channel row")
                    continue
                fragment = row["row_html"]
                check(compact(fragment) in compact(listing) and compact(fragment) in compact(history),
                      "Channel update row differs from the list or history navigation")
                check(f'name="csrf" value="{token}"' in fragment, "Channel fragment lost the session token")
            known = response_json(cookie, f"/unread?known_through={left}")
            check(all("row_html" not in row for row in known["conversations"]), "Known channel rows were returned")

            def outcome(channel):
                return response_json(cookie, f"/submission?id={identifier}&conversation={channel}")

            check(submit_to(cookie, token, None, identifier, "first submission") in (200, 202), "Default send failed")
            label_a = irc.barrier(0)
            irc.pong(conn, label_a)
            eventually(lambda: not outcome(first)["feedback_pending"], "Default send pending")
            check(submit_to(cookie, token, other, identifier, "other submission") in (200, 202), "Second send failed")
            label_b = irc.barrier(1)
            check(irc.labels_seen == [label_a, label_b] and label_a != label_b and len(label_b) <= 64,
                  "Same submission ID produced colliding IRC labels")
            # A late failure and echo from the first channel arrive during the second send.
            irc.send(conn, f"@label={label_a} :local 404 Collector #send :First channel rejected\r\n".encode())
            irc.send(conn, b":Collector!test@localhost PRIVMSG #send :first submission\r\n")
            ping(irc, conn, "Collector", "late-result")
            check(outcome(first)["state"] == "failed", outcome(first))
            check(outcome(other)["text"] == "other submission" and outcome(other)["feedback_pending"], outcome(other))
            irc.pong(conn, label_b)
            eventually(lambda: not outcome(other)["feedback_pending"], "Other send pending")
            check(outcome(other)["state"] == "sent", outcome(other))
            check(submit_to(cookie, token, other, identifier, "other submission") == 200, "Retry was not idempotent")
            check(irc.wire_messages() == [("Collector", "PRIVMSG #send :first submission"),
                                          ("Collector", "PRIVMSG #other :other submission")], irc.wire_messages())
            irc.send(conn, b":Peer!test@localhost PRIVMSG #other :live reply\r\n")
            irc.send(conn, b":local 404 Collector #other :Only other channel feedback\r\n")
            ping(irc, conn, "Collector", "live-reply")
            changes = response_json(cookie, f"/updates?conversation={other}&after=0&revision=0&pending={identifier}")
            check("live reply" in str(changes["messages"]) and "first submission" not in str(changes), changes)
            check("Only other channel feedback" in response_json(cookie, f"/send-availability?conversation={other}")["feedback"],
                  "Channel feedback was lost")
            check("Only other channel feedback" not in response_json(cookie, "/send-availability?conversation=" + selected_conversation(cookie))["feedback"],
                  "Channel feedback leaked into the default conversation")
            original_feedback = response_json(cookie, "/send-availability?conversation=" + selected_conversation(cookie))["feedback"]
            irc.send(conn, b":local 404 Collector #other :#send\r\n")
            ping(irc, conn, "Collector", "feedback-target")
            check(response_json(cookie, f"/send-availability?conversation={other}")["feedback"].endswith(": #send"),
                  "Reason was not displayed on the addressed channel")
            check(response_json(cookie, "/send-availability?conversation=" + selected_conversation(cookie))["feedback"] == original_feedback,
                  "The rejection reason was interpreted as a channel target")
            check_messages(cookie, f"/history?conversation={other}", ["history #other", "other submission", "live reply"])

            retry_id = uuid.uuid4().hex
            irc.auto_pong = True
            with closing(connect_archive(archive)) as db, db:
                db.execute("CREATE TRIGGER unavailable_result BEFORE UPDATE OF state ON OutgoingSubmission WHEN NEW.conversationId IN (SELECT idx FROM Conversation WHERE kind='channel' AND target='#other') BEGIN SELECT RAISE(FAIL,'temporary write failure'); END")
            check(submit_to(cookie, token, other, retry_id, "unknown in other") in (200, 202), "Reserve failed")
            result_path = f"/submission?id={retry_id}&conversation="
            eventually(lambda: response_json(cookie, result_path + str(other))["state"] == "unknown",
                       "Unpersisted outcome was not visible")
            check(submit_to(cookie, token, first, retry_id, "sent in first") in (200, 202), "Independent send failed")
            eventually(lambda: response_json(cookie, result_path + str(first))["state"] == "sent",
                       "Unpersisted outcome crossed channel boundaries")
            with closing(connect_archive(archive)) as db, db:
                db.execute("DROP TRIGGER unavailable_result")
            check(response_json(cookie, result_path + str(other))["state"] == "unknown", "Recovery lost the outcome")
            check(response_json(cookie, result_path + str(first))["state"] == "sent", "Recovery changed the other send")
            baseline = irc.wire_messages()
            for invalid, expected_status in (("0", 400), ("-1", 400), ("1x", 400), ("9223372036854775808", 400),
                                             ("999999", 404), (foreign_user, 404), (foreign_server, 404)):
                for endpoint in (f"/history?conversation={invalid}", f"/updates?after=0&revision=0&conversation={invalid}",
                                 f"/send-availability?conversation={invalid}", f"/submission?id={identifier}&conversation={invalid}"):
                    status, _, body = request(path=endpoint, cookie=cookie)
                    check(status == expected_status and "first submission" not in body, (endpoint, status))
                check(submit_to(cookie, token, invalid, uuid.uuid4().hex, "wrong target") == expected_status, invalid)
            check(request(path=f"/history?conversation={first}&conversation={other}", cookie=cookie)[0] == 400,
                  "Ambiguous channel selector was accepted")
            check(request(path=f"/history?conversation={first}&CONVERSATION={other}", cookie=cookie)[0] == 400,
                  "Mixed-case channel selectors were accepted")
            check(request(path="/updates?AFTER=0&revision=0", cookie=cookie)[0] == 400,
                  "Uppercase update cursor was accepted")
            check(submit_to(cookie, "0" * 64, other, uuid.uuid4().hex, "bad csrf") == 403, "Forged CSRF accepted")
            sign_out(cookie)
            check(request(path=f"/history?conversation={other}", cookie=cookie)[0] == 303, "History session survived sign-out")
            check(request(path=f"/submission?id={identifier}&conversation={other}", cookie=cookie)[0] == 401, "Status leaked")
            check(submit_to(cookie, token, other, uuid.uuid4().hex, "signed out") == 401, "Expired session sent")
            check(irc.wire_messages() == baseline, "Rejected request sent IRC traffic")
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            check_messages(cookie, f"/history?conversation={other}", ["history #other", "other submission", "live reply"])
            check(outcome(first)["state"] == "failed" and outcome(other)["state"] == "sent", "Result changed on restart")
    finally:
        irc.close()
    print("PASS: scoped links, large IDs, same-ID sends, delayed feedback, live history, sign-out and restart")


def plain_feedback_case(executable, directory, certs):
    irc = FeedbackIrc(labels=False)
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values):
            pass
        first, other, left, *_ = seed_channels(archive, values)
        with web_server(executable, directory, irc, values) as conn:
            irc.wait("Collector", "JOIN :#other")
            cookie = login(values)
            token = csrf(cookie)

            def outcome(channel, identifier):
                return response_json(cookie, f"/submission?id={identifier}&conversation={channel}")

            def submit(channel, text):
                identifier = uuid.uuid4().hex
                check(submit_to(cookie, token, channel, identifier, text) in (200, 202), "Plain send failed")
                return identifier

            timed_out = submit(first, "missing first-channel barrier")
            irc.barrier(0)
            eventually(lambda: not outcome(first, timed_out)["feedback_pending"], "Missing barrier did not time out")
            check(outcome(first, timed_out)["state"] == "sent", outcome(first, timed_out))

            fresh = submit(other, "fresh second-channel submission")
            barrier = irc.barrier(1)
            irc.send(conn, b":local 404 Collector #send :Late first-channel rejection\r\n")
            ping(irc, conn, "Collector", "plain-late-first")
            check(outcome(first, timed_out)["state"] == "sent", "Late plain feedback was attributed to an older send")
            check(outcome(other, fresh)["feedback_pending"], "First-channel feedback changed the second send")
            check("Late first-channel rejection" in response_json(cookie, "/send-availability?conversation=" + selected_conversation(cookie))["feedback"],
                  "Unattributable feedback was not retained on its channel")
            irc.send(conn, b":local 404 Collector #other :Fresh second-channel rejection\r\n")
            eventually(lambda: outcome(other, fresh)["state"] == "failed", "A different channel inherited barrier ambiguity")
            irc.pong(conn, barrier)

            ambiguous = submit(first, "later first-channel submission")
            barrier = irc.barrier(2)
            irc.send(conn, b":local 404 Collector #SEND :Ambiguous first-channel rejection\r\n")
            eventually(lambda: outcome(first, ambiguous)["state"] == "unknown", "Equivalent channel spelling lost its ambiguity")
            irc.pong(conn, barrier)

            connections = len(irc.connections)
            irc.send(conn, b"ERROR :Reset attribution\r\n")
            eventually(lambda: len(irc.connections) > connections, "IRC did not reconnect")
            eventually(lambda: response_json(cookie, "/send-availability?conversation=" + selected_conversation(cookie))["available"], "Rejoined channel unavailable")
            conn = irc.connections[-1]
            archived = response_json(cookie, f"/updates?conversation={left}&after=0&revision=0")["membership_status"]
            check(archived == "Archived", "Reconnect relabeled an archived channel as joining")
            reset = submit(first, "fresh connection submission")
            barrier = irc.barrier(3)
            irc.send(conn, b":local 404 Collector #send :Fresh connection rejection\r\n")
            eventually(lambda: outcome(first, reset)["state"] == "failed", "Channel ambiguity survived a new attempt")
            irc.pong(conn, barrier)
    finally:
        irc.close()
    print("PASS: plain feedback ambiguity stays with equivalent channel names and resets on reconnect")


def browser_case(executable, directory, certs, browser_channel):
    irc = SendingIrc(echo=True)
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values):
            pass
        archive = Path(values["data_path"]) / "Archive.db"
        seed_channels(archive, values)
        with closing(connect_archive(archive)) as db, db:
            key = values["user_id"], values["irc_server_name"], "#other"
            anchor = db.execute("SELECT idx FROM Log WHERE message='history #other'").fetchone()[0]
            seed_gap(db, key[0], key[1], key[2], anchor, 2, 3, 0, 0, None)
            seed_logs(db, ((None, key[0], key[1], key[2], 4, 'Peer', 5, f'recent {i}', 1, 0) for i in range(100)))
        with web_server(executable, directory, irc, values):
            irc.wait("Collector", "JOIN :#other")
            peer = Peer(irc, "#other")
            try:
                env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
                subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser_channel],
                               env=env, check=True, timeout=60)
                check(peer.transcript == [":Collector!test@localhost PRIVMSG #other :from selected channel"],
                      peer.transcript)
            finally:
                peer.close()
    finally:
        irc.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel", help="Run the Playwright scenario using the named Chromium channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-channel-routing-") as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        routing = root / "routing"
        routing.mkdir()
        routing_case(args.executable.resolve(), routing, root)
        plain = root / "plain"
        plain.mkdir()
        plain_feedback_case(args.executable.resolve(), plain, root)
        if args.browser_channel:
            browser = root / "browser"
            browser.mkdir()
            browser_case(args.executable.resolve(), browser, root, args.browser_channel)
