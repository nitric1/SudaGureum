"""Exercise structured conversation subscriptions through the public TLS endpoint."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, ExitStack
from pathlib import Path
import sqlite3
import ssl
import tempfile
import uuid
import subprocess

from fixture_sql import connect_archive
from channel_join import JoinIrc, join, joined_id
from channel_routing import submit_to

from multiple_servers import Network, add_profile, join_dev
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import csrf, Peer, SendingIrc
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare
from wss_client import Client, Conversation


def opened(client, ident, server, channel, generation, **extra):
    client.send_request(ident, "conversation.open", params=dict(server=server, conversation=channel, generation=generation, **extra))
    result = client.result(ident)
    check(result["type"] == "result", result)
    return result["data"]


def batch(client):
    message = client.events.pop(0) if client.events else client.receive()
    check(message.get("type") == "event" and message.get("event") == "conversation.batch", message)
    return message["data"]


def through(client, entries, target, generation):
    while not entries or entries[-1]["text"] != target:
        data = batch(client)
        check(data["generation"] == generation, data)
        check(len(data["entries"]) <= 50, "Unbounded message batch")
        entries.extend(data["entries"])
        if entries:
            check(data["position"]["message"] == entries[-1]["id"], "Cursor passed delivered entries")
    return entries


def until(client, predicate):
    for _ in range(100):
        data = batch(client)
        if predicate(data):
            return data
    raise AssertionError("State did not converge within bounded deliveries")


def live_case(executable, directory, certs):
    with ExitStack() as stack:
        a = stack.enter_context(closing(Network()))
        b = stack.enter_context(closing(Network()))
        values = prepare(executable, directory, a, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, a, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            server = values["irc_server_name"]
            channel = join_dev(cookie, token, server, "")
            other = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, other, "connect")
            b.wait_registered("OtherNick")
            other_channel = join_dev(cookie, token, other, "")
            client = Client("https://127.0.0.1:44444", cookie, ssl._create_unverified_context())
            try:
                a.send(conn, b":Peer!p@local PRIVMSG #dev :before\r\n")
                ping(a, conn, "Collector", "before-open")
                def arrive():
                    for index in range(135):
                        a.send(conn, f":Peer!p@local PRIVMSG #dev :burst-{index}\r\n".encode())
                    ping(a, conn, "Collector", "burst-finished")
                # Start the read and producer together; all following pages must extend the snapshot exactly.
                with ThreadPoolExecutor(max_workers=1) as workers:
                    client.send_request("open", "conversation.open", params=dict(server=server, conversation=channel, generation="a"))
                    sending = workers.submit(arrive)
                    snapshot = client.result("open")["data"]
                    sending.result()
                entries = through(client, list(snapshot["entries"]), "burst-134", "a")
                ids = [int(entry["id"]) for entry in entries]
                check(ids == sorted(set(ids)), "History handoff repeated or reordered an entry")
                with closing(connect_archive(archive)) as db:
                    expected = db.execute("SELECT idx,message FROM Log WHERE idx>=? AND conversationId IN (SELECT idx FROM Conversation WHERE kind='channel' AND target='#dev') ORDER BY idx", (ids[0],)).fetchall()
                check([(int(entry["id"]), entry["text"]) for entry in entries] == expected, "Snapshot handoff lost entries")
                check(all(entry["kind"] == "message" and entry["direction"] == "incoming" and entry["sender"] == "Peer"
                          and isinstance(entry["timestamp"], str) for entry in entries), entries)
                client.send_request("wrong", "conversation.open", params=dict(server=other, conversation=channel, generation="wrong"))
                check(client.result("wrong")["error"]["code"] == "conversation_not_found", "Mismatched ownership accepted")
                a.send(conn, b":Peer!p@local PRIVMSG #dev :held-old\r\n")
                ping(a, conn, "Collector", "held-before-switch")
                second = opened(client, "switch", other, other_channel, "b")
                check(second["server"] == other and second['conversation'] == other_channel and not second["entries"], second)
                for event in client.events:
                    check(event["data"]["generation"] == "a" and event["data"]["server"] == server, event)
                client.events.clear()
                b.send(b.connections[0], b":Other!p@local PRIVMSG #dev :other-server\r\n")
                through(client, [], "other-server", "b")
                checked_control(cookie, token, server, "stop")
                stopped = opened(client, "saved", server, channel, "saved")
                check(stopped["entries"][-1]["text"] == "held-old", "Stopped history is unavailable")
                check(stopped["state"]["collection"]["state"] == "interrupted" and
                      stopped["state"]["collection"]["gaps"], "Stopped A did not expose its collection gap")
                unaffected = opened(client, "unaffected", other, other_channel, "unaffected")
                check(unaffected["state"]["collection"]["state"] == "collecting" and
                      not unaffected["state"]["collection"]["gaps"], "Server A interrupted server B collection")
                client.events.clear()
                b.send(b.connections[0], b":Other!p@local PRIVMSG #dev :B keeps collecting\r\n")
                through(client, [], "B keeps collecting", "unaffected")
            finally:
                client.close()
    print("PASS: WSS snapshot handoff, bounded pages, stable structured IDs, channel switching/ownership and stopped history")


def state_case(executable, directory, certs):
    with closing(JoinIrc()) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            channel = joined_id(join(cookie, token, "#send"))
            client = Client("https://127.0.0.1:44444", cookie, ssl._create_unverified_context())
            try:
                snapshot = opened(client, "open", values["irc_server_name"], channel, "state")
                check(snapshot["state"]["collection"]["state"] == "collecting", snapshot)
                irc.send(conn, b":local 332 Collector #send :quiet topic\r\n")
                topic = until(client, lambda d: d["state"]["topic"]["text"] == "quiet topic")
                check(not topic["entries"] and topic["state"]["topic"]["state"] == "current", topic)
                # The own PART, permanent refusal and successful JOIN all occur without chat text.
                irc.held.add("#send")
                irc.send(conn, b":Collector!p@local PART #send :lost membership\r\n")
                interrupted = until(client, lambda d: d["state"]["collection"]["state"] == "interrupted")
                gap = interrupted["state"]["collection"]["gaps"][-1]
                check(gap["resumed_at"] is None and not interrupted["entries"], interrupted)
                irc.send(conn, b":local 473 Collector #send :Invite only\r\n")
                refused = until(client, lambda d: d["state"]["membership"]["state"] == "refused")
                check(not refused["state"]["send"]["available"] and not refused["entries"], refused)
                check(joined_id(join(cookie, token, "#send")) == channel, "Rejoin changed identity")
                SendingIrc.confirm(irc, conn, "#send")
                resumed = until(client, lambda d: d["state"]["send"]["available"])
                closed = resumed["state"]["collection"]["gaps"][-1]
                check(closed["id"] == gap["id"] and closed["resumed_at"] is not None and not resumed["entries"], resumed)
                irc.send(conn, b":local 404 Collector #send :Cannot send to channel\r\n")
                feedback = until(client, lambda d: "Cannot send" in d["state"]["send"]["feedback"])
                check(not feedback["entries"], feedback)
                with closing(Peer(irc, "#send")) as peer:
                    ident = uuid.uuid4().hex
                    check(submit_to(cookie, token, channel, ident, "web submission") in (200, 202), "Web send failed")
                    outcome = until(client, lambda d: any(s["id"] == ident and s["state"] == "sent"
                                                        for s in d["state"]["submissions"]["changes"]))
                    check(any(s["message"] for s in outcome["state"]["submissions"]["changes"] if s["id"] == ident), outcome)
                    eventually(lambda: len(peer.transcript) == 1, "Submission was not delivered exactly once")
            finally:
                client.close()
    print("PASS: idle topic, membership/refusal/rejoin, updated collection gap, send feedback and web submission outcomes over WSS")


def resumed(client, ident, server, channel, generation, position):
    data = opened(client, ident, server, channel, generation, position=position)
    batches = [data]
    while data["more"]:
        data = batch(client)
        check(data["generation"] == generation and len(data["entries"]) <= 50, data)
        batches.append(data)
    return batches


def resume_case(executable, directory, certs):
    with closing(Network()) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        server = values["irc_server_name"]
        context = ssl._create_unverified_context()
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            channel = join_dev(cookie, csrf(cookie), server, "")
            client = Client("https://127.0.0.1:44444", cookie, context)
            snapshot = opened(client, "initial", server, channel, "initial")
            position = snapshot["position"]
            irc.send(conn, b":Peer!p@local PRIVMSG #dev :seen-unsaved\r\n")
            seen = through(client, [], "seen-unsaved", "initial")
            client.close()  # The client applied this delivery but did not save its newer position.
            for index in range(131):
                irc.send(conn, f":Peer!p@local PRIVMSG #dev :offline-{index}\r\n".encode())
            ping(irc, conn, "Collector", "offline-finished")
            client = Client("https://127.0.0.1:44444", cookie, context)
            try:
                batches = resumed(client, "resume", server, channel, "resume", position)
                check(batches[0]["mode"] == "resumed" and len(batches) >= 3, batches)
                entries = [entry for data in batches for entry in data["entries"]]
                check([entry["text"] for entry in entries] == ["seen-unsaved"] + [f"offline-{i}" for i in range(131)],
                      "Offline catch-up skipped or repeated a page")
                applied = Conversation("resume")
                applied.entries.update((entry["id"], entry) for entry in seen)
                for data in batches:
                    check(applied.apply(data), "Active generation rejected")
                    position = applied.position  # Save only after the entire batch has been applied.
                check(len(applied.entries) == 132, "Overlapping replay was counted twice")
                check(all(data["state"]["collection"]["state"] == "collecting" and not data["state"]["collection"]["gaps"]
                          for data in batches), "A web outage created an IRC collection gap")
                empty = resumed(client, "empty", server, channel, "empty", position)
                check(len(empty) == 1 and not empty[0]["entries"] and not empty[0]["more"], "Empty resume did not complete")
                bad = dict(position, message="9223372036854775807")
                fresh = opened(client, "stale", server, channel, "fresh", position=bad)
                check(fresh["mode"] == "fresh_state" and fresh["history"] == "recent" and
                      fresh["reset"] == "message_boundary_unavailable" and len(fresh["entries"]) == 50, fresh)
                mismatched = opened(client, "mismatch", server, channel, "mismatch", position=dict(position, conversation="99999"))
                check(mismatched["mode"] == "fresh_state" and mismatched["reset"] == "conversation_mismatch", mismatched)
                future = opened(client, "future", server, channel, "future",
                                position=dict(position, submission="9223372036854775807", epoch="previous-process"))
                check(future["mode"] == "fresh_state" and future["history"] == "continued" and not future["entries"] and
                      future["reset"] == "durable_position_unavailable", future)
                applied.generation = "future"
                applied.submissions["obsolete"] = {}
                applied.gaps["obsolete"] = {}
                applied.apply(future)
                check(len(applied.entries) == 132 and "obsolete" not in applied.submissions and "obsolete" not in applied.gaps,
                      "Durable reset retained obsolete state or discarded validated messages")
                transient = opened(client, "transient", server, channel, "transient", position=dict(position, send="18446744073709551615"))
                check(transient["mode"] == "fresh_state" and transient["history"] == "continued" and
                      transient["reset"] == "transient_position_unavailable", transient)
                client.send_request("invalid", "conversation.open", params=dict(server=server, conversation=channel, generation="bad",
                                                                                  position=dict(position, message="invalid")))
                check(client.result("invalid")["error"]["code"] == "invalid_request", "Malformed position accepted")
                position = resumed(client, "save", server, channel, "save", position)[-1]["position"]
            finally:
                client.close()
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            irc.send(conn, b":Peer!p@local PRIVMSG #dev :after-restart\r\n")
            ping(irc, conn, "Collector", "restart-receipt")
            client = Client("https://127.0.0.1:44444", cookie, context)
            try:
                recovered = resumed(client, "restart", server, channel, "restart", position)
                first = recovered[0]
                check(first["mode"] == "fresh_state" and first["history"] == "continued" and
                      first["reset"] == "process_restarted" and first["position"]["epoch"] != position["epoch"], first)
                check([entry["text"] for data in recovered for entry in data["entries"]] == ["after-restart"], recovered)
                check(any(gap["resumed_at"] is not None for data in recovered for gap in data["state"]["collection"]["gaps"]),
                      "Restart did not reconcile the saved collection gap")
            finally:
                client.close()
    print("PASS: overlapping replay, multi-batch/empty resume, invalid/stale/cross-channel positions and process restart with durable history")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--native-check", type=Path, help="Also run deterministic held-transport checks")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-conversation-") as temporary:
        directory = Path(temporary)
        if args.native_check:
            native_directory = directory / "native"
            native_directory.mkdir()
            subprocess.run([str(args.native_check.resolve()), str(native_directory)], check=True)
        certificate(directory, "openssl")
        live = directory / "live"
        live.mkdir()
        live_case(args.executable.resolve(), live, directory)
        state_directory = directory / "state"
        state_directory.mkdir()
        state_case(args.executable.resolve(), state_directory, directory)
        resume_directory = directory / "resume"
        resume_directory.mkdir()
        resume_case(args.executable.resolve(), resume_directory, directory)
        from members_wss import protocol_case, bounds_case, controls_case
        from roster_nick import rename_case
        for name, run in (("members", protocol_case), ("member-bounds", bounds_case), ("member-renames", rename_case), ("member-controls", controls_case)):
            target = directory / name
            target.mkdir()
            run(args.executable.resolve(), target, directory)


if __name__ == "__main__":
    main()
