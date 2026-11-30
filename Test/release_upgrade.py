"""Open data written by a 0.4 executable with the current browser and an independent WSS client."""

import argparse
from contextlib import closing, ExitStack
import os
from pathlib import Path
import socket
import sqlite3
import ssl
import subprocess
import tempfile
import uuid

from account_wss import account_open, unread
from channel_part import state
from channel_routing import response_json, submit_to
from channel_unread import acknowledge, row_id
from conversation_wss import opened, until
from http_connections import expect_closed
from multiple_servers import Network, add_profile, join_dev
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import Peer, csrf
from stage2_integration import eventually
from stage3_auth import login, sign_out, web_server
from stage3_history import prepare
from stage3_setup import accounts, PASSWORD
from wss_client import Client, sign_in


def schema(path):
    with closing(sqlite3.connect(path)) as db:
        return db.execute("SELECT type,name,sql FROM sqlite_master ORDER BY type,name").fetchall()


def wait_archived(archive, text):
    with closing(sqlite3.connect(archive)) as db:
        eventually(lambda: db.execute("SELECT 1 FROM Log WHERE message=?", (text,)).fetchone(),
                   f"Missing archive entry {text!r}")


def verify_collection_after_session(end, base, context, values, archive, conversations):
    cookie = sign_in(base, values["user_id"], PASSWORD, context)
    (first_server, first, peer_a), (second_server, second, _) = conversations
    attempt = uuid.uuid4().hex
    with ExitStack() as stack:
        clients = []
        for _ in range(3):
            client = Client(base, cookie, context)
            stack.callback(client.dispose)
            clients.append(client)
        idle, sender, reader = clients
        check(idle.command("catalog.list")["type"] == "result", "Idle client could not discover channels")
        opened(reader, "old-view", second_server, second, end)
        with closing(sqlite3.connect(archive)) as db:
            saved_read = db.execute("SELECT readPosition FROM Channel WHERE idx=?", (second,)).fetchone()[0]
        if end == "logout":
            sign_out(cookie)
        expect_closed(idle)
        for server, _, peer in conversations:
            text = f"{server} after {end}"
            peer.send(text)
            wait_archived(archive, text)
        displayed = row_id(archive, f"{second_server} after {end}")
        check(int(displayed) > saved_read, "Fixture needs a message beyond the saved read position")
        for client, operation, params in (
            (sender, "submission.send", dict(server=first_server, channel=first, id=attempt, text=attempt)),
            (reader, "conversation.read", dict(server=second_server, channel=second, displayed=displayed)),
        ):
            try:
                client.send_request("after-" + end, operation, params=params)
            except (ConnectionError, ssl.SSLEOFError):
                pass
            expect_closed(client)
        with closing(sqlite3.connect(archive)) as db:
            check(db.execute("SELECT readPosition FROM Channel WHERE idx=?", (second,)).fetchone()[0] == saved_read,
                  f"Read position advanced after {end}")
            check(not db.execute("SELECT 1 FROM OutgoingSubmission WHERE submissionId=?", (attempt,)).fetchone(),
                  f"A submission was reserved after {end}")
        check(not any(line.endswith(" :" + attempt) for line in peer_a.transcript), f"IRC send escaped {end}")
    with closing(Client(base, sign_in(base, values["user_id"], PASSWORD, context), context)) as fresh:
        for server, channel, _ in conversations:
            history = opened(fresh, "history-" + channel, server, channel, "after-" + end)
            check(any(e["text"] == f"{server} after {end}" for e in history["entries"]),
                  "New sign-in could not recover the correct server history")


def seed_previous(values, networks, archive, saved_id, stack):
    a, b = networks
    original = values["irc_server_name"]
    cookie = login(values)
    token = csrf(cookie)
    other = add_profile(cookie, token, b.port, archive)
    checked_control(cookie, token, other, "connect")
    b.wait_registered("OtherNick")
    first = join_dev(cookie, token, original, "")
    second = join_dev(cookie, token, other, "")
    for channel in (first, second):
        state(cookie, channel, "Joined")
    peer_a = stack.enter_context(closing(Peer(a, "#dev")))
    peer_b = stack.enter_context(closing(Peer(b, "#dev")))
    peer_a.send("already read on 0.4")
    wait_archived(archive, "already read on 0.4")
    boundary = row_id(archive, "already read on 0.4")
    check(acknowledge(cookie, token, first, boundary)[0] == 200, "0.4 read acknowledgement failed")
    check(submit_to(cookie, token, first, saved_id, "sent from 0.4") in (200, 202), "0.4 send failed")
    eventually(lambda: any(line.endswith(" :sent from 0.4") for line in peer_a.transcript), "No 0.4 peer receipt")

    def settled():
        record = response_json(cookie, f"/submission?channel={first}&id={saved_id}")
        return record["state"] == "sent" and not record["feedback_pending"]

    eventually(settled, "0.4 send did not settle")
    peer_b.send("OtherNick: saved on 0.4")
    wait_archived(archive, "OtherNick: saved on 0.4")
    return [(original, first, peer_a), (other, second, peer_b)], boundary


def interrupt_send(browser, a, conn_a, observer, conversations):
    (original, first, peer_a), (other, second, peer_b) = conversations
    a.hold_feedback = True
    print("continue", file=browser.stdin, flush=True)
    check(browser.stdout.readline().strip() == "interrupt A", "Browser did not issue its send")
    a.feedback.get(timeout=5)
    eventually(lambda: any(line.endswith(" :unconfirmed on A") for line in peer_a.transcript),
               "Peer A did not receive the interrupted send")
    conn_a.shutdown(socket.SHUT_RDWR)
    a.hold_feedback = False

    def unknown():
        changes = opened(observer, "inspect", original, first, "inspect")["state"]["submissions"]["changes"]
        return any(row["state"] == "unknown" and row["text"] == "unconfirmed on A" for row in changes)

    eventually(unknown, "Interrupted IRC outcome did not become indeterminate")
    result = observer.send_submission(other, second, uuid.uuid4().hex, "B stayed connected")
    check(result["type"] == "result", result)
    eventually(lambda: any(line.endswith(" :B stayed connected") for line in peer_b.transcript),
               "Server B stopped exchanging messages during the interruption on A")


def run(previous, current, directory, chrome):
    with ExitStack() as stack:
        a = stack.enter_context(closing(Network()))
        b = stack.enter_context(closing(Network()))
        values = prepare(previous, directory, a, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        user_db = archive.with_name("User.db")
        saved_id = uuid.uuid4().hex
        with web_server(previous, directory, a, values):
            conversations, boundary = seed_previous(values, (a, b), archive, saved_id, stack)
        (original, first, peer_a), (other, second, peer_b) = conversations

        credentials = accounts(directory)
        schemas = [schema(path) for path in (user_db, archive)]
        base = "https://localhost:44444"
        context = ssl.create_default_context(cafile=str(directory / "cert.pem"))
        with web_server(current, directory, a, values) as conn_a:
            session = sign_in(base, values["user_id"], PASSWORD, context)
            browser_session = login(values)
            state(browser_session, first, "Joined")
            state(browser_session, second, "Joined")
            with closing(Client(base, session, context)) as api:
                catalog = api.command("catalog.list")["data"]["servers"]
                found = {(s["key"], c["id"]) for s in catalog for c in s["channels"] if c["name"] == "#dev"}
                check(found == {(original, first), (other, second)}, "Saved same-name channel identities changed")
                initial = account_open(api)
                check(unread(initial, first)["read_position"] == boundary, "0.4 read position changed")
                check(unread(initial, second)["count"] == "1", "0.4 unread count changed")
                saved = api.get_submission(original, first, saved_id)
                check(saved["data"]["text"] == "sent from 0.4" and saved["data"]["state"] == "sent",
                      "Saved 0.4 submission not recoverable")

            with closing(Client(base, session, context)) as api:
                old = opened(api, "view", original, first, "first")
                check(any(e["text"] == "sent from 0.4" for e in old["entries"]), "Saved 0.4 history missing")
                env = dict(os.environ, SUDA_TEST_SESSION=browser_session)
                command = ["node", str(Path(__file__).with_suffix(".cjs")), chrome, first, second]
                with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=env) as browser:
                    try:
                        check(browser.stdout.readline().strip() == "ready", "Browser failed to open the two saved channels")
                        peer_a.send("live peer on A")
                        live = until(api, lambda d: any(e["text"] == "live peer on A" for e in d["entries"]))
                        sent = api.send_submission(original, first, uuid.uuid4().hex, "independent reply")
                        check(sent["type"] == "result", sent)
                        eventually(lambda: any(line.endswith(" :independent reply") for line in peer_a.transcript),
                                   "Independent reply missed the peer")
                        read = api.acknowledge_read(original, first, live["position"]["message"])
                        check(read["type"] == "result", read)
                        position = live["position"]
                        api.close()
                        peer_b.send("OtherNick: new on B")
                        peer_a.send("A after web disconnect")
                        wait_archived(archive, "A after web disconnect")
                        with closing(Client(base, session, context)) as resumed:
                            recovered = opened(resumed, "resume", original, first, "second", position=position)
                            check(recovered["mode"] == "resumed" and
                                  any(e["text"] == "A after web disconnect" for e in recovered["entries"]),
                                  "Could not resume the upgraded history")
                            wrong = resumed.get_submission(other, first, saved_id)
                            check(wrong["type"] == "error", "Mismatched server and channel accepted")
                            fresh = opened(resumed, "fresh", other, second, "third", position=position)
                            check(fresh["mode"] == "fresh_state", "Wrong-conversation position did not reset")
                        with closing(Client(base, session, context)) as observer:
                            interrupt_send(browser, a, conn_a, observer, conversations)
                        print("recover", file=browser.stdin, flush=True)
                        check(browser.wait(timeout=45) == 0, "Chrome upgrade scenario failed")
                    finally:
                        if browser.poll() is None:
                            browser.kill()
                check(sum(line.endswith(" :independent reply") for line in peer_a.transcript) == 1 and
                      not any(line.endswith(" :independent reply") for line in peer_b.transcript), "Duplicate or misrouted reply")
                check(sum(line.endswith(" :unconfirmed on A") for line in peer_a.transcript) == 1,
                      "Browser recovery retried an indeterminate send")
            state(browser_session, first, "Joined")
            verify_collection_after_session("logout", base, context, values, archive, conversations)
        values["web_session_lifetime_sec"] = "3"
        with web_server(current, directory, a, values):
            for channel in (first, second):
                state(login(values), channel, "Joined")
            verify_collection_after_session("expiry", base, context, values, archive, conversations)
        check(credentials == accounts(directory) and schemas == [schema(path) for path in (user_db, archive)],
              "Opening 0.4 data changed credentials or the database schema")
    print("PASS: 0.4 credentials, schemas, history, send and read position survive; two browser tabs and an independent WSS client exchange live traffic across two IRC networks")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--previous-executable", required=True, type=Path, help="SudaGureum 0.4 executable")
    parser.add_argument("--browser-channel", default="chrome")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-release-upgrade-") as folder:
        directory = Path(folder)
        certificate(directory, "openssl")
        run(args.previous_executable.resolve(), args.executable.resolve(), directory, args.browser_channel)
