"""Exercise authenticated WSS submissions, recovery and IRC outcomes over the real TLS listener."""

import argparse
from contextlib import closing
from pathlib import Path
import socket
import sqlite3
import ssl
import tempfile
import uuid

from stage1_integration import check
from stage1_send import Peer, SendingIrc
from stage2_integration import eventually, ping
from stage2_outcomes import FeedbackIrc
from stage3_auth import certificate, login, sign_out, web_server
from stage3_history import prepare
from wss_client import Client

BASE = "https://127.0.0.1:44444"
CONTEXT = ssl._create_unverified_context()


def catalog(client):
    client.send_request("catalog")
    server = client.result("catalog")["data"]["servers"][0]
    return server["key"], server["channels"][0]["id"]


def settled(client, server, channel, identifier, state):
    found = []
    def ready():
        result = client.get_submission(server, channel, identifier)
        if result["type"] == "result" and result["data"]["state"] == state and not result["data"]["feedback_pending"]:
            found.append(result["data"])
            return True
        return False
    eventually(ready, f"WSS submission did not settle as {state}")
    return found[-1]


def recovered_send(executable, directory, certs):
    with closing(SendingIrc(echo=True)) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn, closing(Peer(irc, "#send")) as peer:
            cookie = login(values)
            client = Client(BASE, cookie, CONTEXT)
            server, channel = catalog(client)
            identifier, text = uuid.uuid4().hex, "one WSS send after lost result"
            # Send the request but deliberately lose all its replies after the peer sees it.
            client.send_request("lost-result", "submission.send", params=dict(server=server, channel=channel, id=identifier, text=text))
            eventually(lambda: len(peer.transcript) == 1, "Peer missed WSS send")
            client.dispose()
            peer.send("reply during WSS outage")
            ping(irc, conn, "Collector", "outage-reply-archived")
            client = Client(BASE, cookie, CONTEXT)
            try:
                recovered = settled(client, server, channel, identifier, "sent")
                check(recovered["text"] == text and recovered["archive_id"], recovered)
                repeated = client.send_submission(server, channel, identifier, text)
                check(repeated["data"]["archive_id"] == recovered["archive_id"], repeated)
                conflict = client.send_submission(server, channel, identifier, "different text")
                check(conflict["error"]["code"] == "submission_conflict", conflict)
                check(client.get_submission(server, channel, uuid.uuid4().hex)["error"]["code"] == "submission_not_found", "Absent lookup succeeded")
                for operation, extra in (("submission.send", dict(text="private")), ("submission.get", {})):
                    wrong = client.command(operation, server="wrong-server", channel=channel, id=identifier, **extra)
                    check(wrong["error"]["code"] == "conversation_not_found", wrong)
                    wrong = client.command(operation, server=server, channel="9223372036854775807", id=identifier, **extra)
                    check(wrong["error"]["code"] == "conversation_not_found", wrong)
                for text in ("", "line\r\ninjection", "control\x01", "nul\0text", "x" * 512):
                    result = client.send_submission(server, channel, uuid.uuid4().hex, text)
                    check(result["error"]["code"] == "invalid_content", result)
                invalid = client.command("submission.send", server=server, channel=channel, id=identifier, text="hello", unread_scope="forged")
                check(invalid["error"]["code"] == "invalid_request", invalid)
                client.send_request("open", "conversation.open", params=dict(server=server, channel=channel, generation="recovered"))
                entries = client.result("open")["data"]["entries"]
                check([entry["text"] for entry in entries] == ["one WSS send after lost result", "reply during WSS outage"], entries)
                with closing(sqlite3.connect(archive)) as db:
                    check(db.execute("SELECT count(*) FROM Log WHERE message=?", (recovered["text"],)).fetchone()[0] == 1,
                          "Echo created duplicate outgoing history")
                other_cookie = login(values)
                other = Client(BASE, other_cookie, CONTEXT)
                try:
                    sign_out(cookie)
                    try:
                        client.send_submission(server, channel, uuid.uuid4().hex, "revoked mutation")
                        raise AssertionError("Revoked send returned data")
                    except (EOFError, OSError, ValueError):
                        pass
                    check(other.get_submission(server, channel, identifier)["type"] == "result", "Unrelated session lost access")
                    peer.send("IRC survives web revocation")
                    ping(irc, conn, "Collector", "after-revocation")
                    writes = [line for nick, line in irc.wire_messages() if nick == "Collector"]
                    receipts = peer.transcript.count(f":Collector!test@localhost PRIVMSG #send :{recovered['text']}")
                    check(len(writes) == receipts == 1, "Recovery/conflict/revocation transmitted another send")
                finally:
                    other.close()
            finally:
                client.dispose()
    print("PASS: TLS WSS lost-result lookup, one peer send/echo row, ownership, content/conflict, revocation and independent session")


def feedback(executable, directory, certs):
    with closing(FeedbackIrc()) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            client = Client(BASE, login(values), CONTEXT)
            try:
                server, channel = catalog(client)
                rejected = uuid.uuid4().hex
                client.send_submission(server, channel, rejected, "WSS refused")
                barrier = irc.barrier(0)
                irc.reject(conn, "WSS channel is moderated")
                failed = settled(client, server, channel, rejected, "failed")
                check("moderated" in failed["detail"] and failed["text"] == "WSS refused", failed)
                irc.pong(conn, barrier)
                uncertain = uuid.uuid4().hex
                client.send_submission(server, channel, uncertain, "WSS uncertain")
                irc.barrier(1)
                conn.shutdown(socket.SHUT_RDWR)
                unknown = settled(client, server, channel, uncertain, "unknown")
                check(unknown["text"] == "WSS uncertain", unknown)
                check(client.send_submission(server, channel, uncertain, "WSS uncertain")["data"]["state"] == "unknown", "Unknown reservation replayed")
                check(len(irc.wire_messages()) == 2, "Outcome lookup/reuse retransmitted")
            finally:
                client.close()
    print("PASS: WSS IRC refusal and indeterminate result preserve exact text without replay")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-submission-wss-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, run in (("recovery", recovered_send), ("feedback", feedback)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)


if __name__ == "__main__":
    main()
