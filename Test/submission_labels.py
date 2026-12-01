"""Verify exact submission-label proof for rewritten own echoes using loopback IRC."""
import argparse
from contextlib import closing
from pathlib import Path
import sqlite3
import tempfile
import uuid

from composer_commands import CommandIrc
from stage1_integration import certificate, check
from stage1_send import Peer
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare
from submission_wss import BASE, CONTEXT, catalog, settled
from wss_client import Client


class EchoIrc(CommandIrc):
    def __init__(self):
        self.variant = "direct"
        self.previous_verified = ""
        super().__init__(labels=True)

    def send(self, conn, data):
        if self.names.get(conn) == "Collector" and data.startswith(b":Collector!") and b" PRIVMSG " in data:
            line = data.decode().rstrip("\r\n")
            params = line.partition(" PRIVMSG ")[2]
            label = self.message_labels.get(params, "")
            if label:
                rewritten = line.partition(" PRIVMSG ")[0] + " PRIVMSG #send :\x01ACTION rewritten by server\x01\r\n"
                if self.variant == "foreign-channel":
                    label = label[:22] + "000000000000ffff" + label[38:]
                elif self.variant == "old-attempt":
                    label = ("A" if label[0] != "A" else "B") + label[1:]
                elif self.variant == "unknown-id":
                    label = label[:38] + "A" * 22
                if self.variant in ("direct", "batch") and self.previous_verified:
                    super().send(conn, (f"@label={self.previous_verified} " + rewritten).encode())
                if self.variant == "batch":
                    super().send(conn, f"@label={label} :local BATCH +echo labeled-response\r\n".encode())
                    super().send(conn, ("@batch=echo " + rewritten).encode())
                    super().send(conn, b":local BATCH -echo\r\n")
                else:
                    super().send(conn, (f"@label={label} " + rewritten).encode())
                if self.variant in ("direct", "batch"):
                    repeated = rewritten.replace("rewritten by server", "rewritten again by server")
                    if self.variant == "batch":
                        super().send(conn, f"@label={label} :local BATCH +repeat labeled-response\r\n".encode())
                        super().send(conn, ("@batch=repeat " + repeated).encode())
                        super().send(conn, b":local BATCH -repeat\r\n")
                    else:
                        super().send(conn, (f"@label={label} " + repeated).encode())
                    self.previous_verified = label
                return
        super().send(conn, data)


def run(executable, root):
    with closing(EchoIrc()) as irc:
        values = prepare(executable, root, irc, root, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, root, irc, values) as conn, closing(Peer(irc, "#send")) as peer:
            with closing(Client(BASE, login(values), CONTEXT)) as client:
                server, channel = catalog(client)
                expected_rows = {}
                for index, variant in enumerate(("direct", "batch", "foreign-channel", "old-attempt", "unknown-id")):
                    irc.variant = variant
                    identifier, body = uuid.uuid4().hex, "identical intentional action" if index < 2 else "original action " + variant
                    canonical = "\x01ACTION " + body + "\x01"
                    expected_rows[canonical] = expected_rows.get(canonical, 0) + 1
                    client.command("submission.action", server=server, conversation=channel, id=identifier, text=body)
                    result = settled(client, server, channel, identifier, "sent")
                    ping(irc, conn, "Collector", "echo-" + variant)
                    with closing(sqlite3.connect(archive)) as db:
                        check(db.execute("SELECT count(*) FROM Log WHERE message=?", (canonical,)).fetchone() == (expected_rows[canonical],), "Canonical row missing or duplicated")
                        count = db.execute("SELECT count(*) FROM Log WHERE message=?", ("\x01ACTION rewritten by server\x01",)).fetchone()[0]
                        check(count == max(0, index - 1), "Foreign label borrowed an unrelated echo reservation" if index >= 2 else "Verified rewritten echo duplicated history")
                        check(db.execute("SELECT count(*) FROM Log WHERE message=?", ("\x01ACTION rewritten again by server\x01",)).fetchone() == (0,),
                              "Repeated verified rewritten label duplicated history")
                        remaining = db.execute("SELECT count(*) FROM OutgoingEcho WHERE submissionId=?", (identifier,)).fetchone()[0]
                        check(remaining == (0 if index < 2 else 1), "Echo proof consumed the wrong reservation")
                        check(db.execute("SELECT count(*) FROM OutgoingSubmission WHERE submissionId=?", (identifier,)).fetchone() == (1,), "Submission repeated")
                    check(result["text"] == canonical and result["archive_id"], "Verified label changed durable user text")
                eventually(lambda: len(peer.transcript) == 5, "Peer missed an intentional send")
                check(len(peer.transcript) == 5, "Echo handling retransmitted chat")
    print("PASS: direct/batched exact label identity suppresses rewritten echoes; foreign channel, attempt and ID cannot consume reservations")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-submission-labels-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        run(args.executable.resolve(), root)
