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
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_history import prepare
from wss_client import channel_conversations, Client

BASE = "https://127.0.0.1:44444"
CONTEXT = ssl._create_unverified_context()


def catalog(client):
    client.send_request("catalog")
    server = client.result("catalog")["data"]["servers"][0]
    return server["key"], channel_conversations(server)[0]["id"]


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
            client.send_request("lost-result", "submission.send", params=dict(server=server, conversation=channel, id=identifier, text=text))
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
                    wrong = client.command(operation, server="wrong-server", conversation=channel, id=identifier, **extra)
                    check(wrong["error"]["code"] == "conversation_not_found", wrong)
                    wrong = client.command(operation, server=server, conversation="9223372036854775807", id=identifier, **extra)
                    check(wrong["error"]["code"] == "conversation_not_found", wrong)
                for text in ("", "line\r\ninjection", "control\x01", "nul\0text", "x" * 512):
                    result = client.send_submission(server, channel, uuid.uuid4().hex, text)
                    check(result["error"]["code"] == "invalid_content", result)
                invalid = client.command("submission.send", server=server, conversation=channel, id=identifier, text="hello", unread_scope="forged")
                check(invalid["error"]["code"] == "invalid_request", invalid)
                client.send_request("open", "conversation.open", params=dict(server=server, conversation=channel, generation="recovered"))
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


class ActionIrc(SendingIrc):
    def __init__(self, echo, rewrite):
        self.rewrite = rewrite
        super().__init__(echo=echo)

    def send(self, conn, data):
        if self.rewrite and self.names.get(conn) == "Collector" and data.startswith(b":Collector!") and b" PRIVMSG " in data and data.endswith(b"\x01\r\n"):
            data = data[:-3] + b"\r\n"  # Supported semantic equivalent, not a body rewrite.
        super().send(conn, data)


def actions(executable, directory, certs, echo, rewrite=False):
    with closing(ActionIrc(echo, rewrite)) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn, closing(Peer(irc, "#send")) as peer:
            cookie = login(values)
            client = Client(BASE, cookie, CONTEXT)
            server, channel = catalog(client)
            identifier, body = uuid.uuid4().hex, "  waves  hello 한별"
            canonical = "\x01ACTION " + body + "\x01"
            try:
                client.send_request("lost-action", "submission.action", params=dict(server=server, conversation=channel, id=identifier, text=body))
                eventually(lambda: any(line.endswith(" :" + canonical) for line in peer.transcript), "Peer missed ACTION")
                client.dispose()  # Lose the reply; recovery is lookup only on a new WSS.
                client = Client(BASE, cookie, CONTEXT)
                recovered = settled(client, server, channel, identifier, "sent")
                check(recovered["text"] == canonical and recovered["archive_id"], recovered)
                repeated = client.command("submission.action", server=server, conversation=channel, id=identifier, text=body)
                check(repeated["data"]["archive_id"] == recovered["archive_id"], repeated)
                conflict = client.send_submission(server, channel, identifier, body)
                check(conflict["error"]["code"] == "submission_conflict", "Plain text claimed an action ID")
                for operation in ("submission.send", "submission.action"):
                    for text in ("\x01ACTION raw\x01", "bad\r\n", "bad\0"):
                        invalid = client.command(operation, server=server, conversation=channel, id=uuid.uuid4().hex, text=text)
                        check(invalid["error"]["code"] == "invalid_content", invalid)
                maximum = 512 - len("PRIVMSG #send :\r\n".encode()) - 9
                boundary = "한" * (maximum // 3) + "a" * (maximum % 3)
                for text, expected in (("", "invalid_content"), (boundary + "a", "invalid_content")):
                    rejected = client.command("submission.action", server=server, conversation=channel, id=uuid.uuid4().hex, text=text)
                    check(rejected["error"]["code"] == expected, rejected)
                limit_id = uuid.uuid4().hex
                check(client.command("submission.action", server=server, conversation=channel, id=limit_id, text=boundary)["type"] == "result", "Boundary ACTION refused")
                settled(client, server, channel, limit_id, "sent")
                ping(irc, conn, "Collector", "actions-complete")
                check(len(peer.transcript) == 2, "Action recovery/rejection retransmitted")
                action_line = "PRIVMSG #send :" + canonical
                check(sum(line == action_line for nick, line in irc.wire_messages()) == 1, "ACTION duplicated on wire")
                check(len(irc.wire_messages()[-1][1].encode()) + 2 == 512, "UTF-8 ACTION boundary not exact")
                with closing(sqlite3.connect(archive)) as db:
                    check(db.execute("SELECT count(*) FROM OutgoingSubmission").fetchone() == (2,), "Invalid actions reserved rows")
                    check(db.execute("SELECT count(*) FROM Log WHERE message=?", (canonical,)).fetchone() == (1,), "Echo duplicated ACTION history")
                status, _, page = request(path="/history?conversation=" + channel, cookie=cookie)
                check(status == 200 and "* Collector " + body in page, "Reloaded ACTION not rendered")
                irc.send(conn, b":Collector!test@localhost PRIVMSG #send :\x01ACTION different body\r\n")
                ping(irc, conn, "Collector", "different-action-body")
                with closing(sqlite3.connect(archive)) as db:
                    check(db.execute("SELECT count(*) FROM Log WHERE message=?", ("\x01ACTION different body",)).fetchone() == (1,), "Different action body was guessed as an echo")
            finally:
                client.dispose()
        # A normal restart keeps the canonical reservation and does not send again.
        with web_server(executable, directory, irc, values):
            with closing(Client(BASE, login(values), CONTEXT)) as current:
                check(current.get_submission(server, channel, identifier)["data"]["text"] == canonical, "Restart lost ACTION payload")
                check(not irc.wire_messages(), "Restart replayed an ACTION")
    print("PASS: typed ACTION UTF-8 limits, raw delimiter rejection, lost-result lookup, one wire/history row and restart", echo, rewrite)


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
        for echo in (False, True):
            directory = root / ("actions-" + str(echo))
            directory.mkdir()
            actions(args.executable.resolve(), directory, root, echo)
        directory = root / "rewritten-action"
        directory.mkdir()
        actions(args.executable.resolve(), directory, root, True, True)


if __name__ == "__main__":
    main()
