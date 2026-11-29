"""Verify server-assigned nicknames and CASEMAPPING across self JOIN, NICK and PART."""

import argparse
from contextlib import closing
from pathlib import Path
import socket
import sqlite3
import tempfile

from stage1_integration import LocalIrc, check
from stage2_integration import ping, rows
from stage3_auth import certificate
from stage5_collection import RecoveryIrc, application, prepare, receive, snapshot, wait_state


class IdentityIrc(RecoveryIrc):
    def __init__(self, mapping, assigned):
        self.identity_mapping = mapping
        self.assigned = assigned
        super().__init__()

    def send(self, conn, data):
        if data.startswith(b":local 001 "):
            data = (f":local 005 {self.assigned} CASEMAPPING={self.identity_mapping} :supported\r\n"
                    f":local 001 {self.assigned} :Welcome\r\n").encode()
        elif data.startswith(b":Collector!") and b" JOIN " in data:
            return  # Tests choose the exact spelling of the self JOIN confirmation.
        LocalIrc.send(self, conn, data)


def identity_case(executable, directory, certificates, mapping, accepted, rejected, renamed):
    assigned = "Archive[Bot]\\^"
    irc = IdentityIrc(mapping, assigned)
    values = prepare(executable, directory, irc, certificates)
    channel = values["irc_channel"]
    try:
        with application(executable, directory, values):
            irc.wait("Collector", f"JOIN :{channel}")
            conn = irc.connections[-1]
            # RPL_WELCOME is authoritative even when it differs from the configured nickname.
            irc.wait("Collector", f"MODE {assigned} :+x")
            for name in ("Collector", rejected):
                irc.send(conn, f":{name}!test@localhost JOIN :{channel}\r\n".encode())
                ping(irc, conn, "Collector", "rejected-" + name)
                check(snapshot(values) == (0, []), "A different nickname began collection")
            irc.send(conn, f":{accepted}!test@localhost JOIN :{channel}\r\n".encode())
            wait_state(values, 1, 0)
            matches = [f"{accepted}: before-nick", f"{accepted}：hello", f"“{accepted}”", f"hi\u00a0{accepted}"]
            before = matches + [f"prefix{accepted}", f"{accepted}-suffix", f"_{accepted}",
                                f"긴{accepted}", f"{accepted}\u0301", f"{rejected}: not this nickname"]
            for message in before:
                receive(irc, conn, values, message)
            irc.send(conn, f":{accepted}!test@localhost NICK :Next[Bot]\\^\r\n"
                     f":{accepted}!test@localhost PART {channel} :old identity\r\n".encode())
            ping(irc, conn, "Collector", "after-nick")
            check(snapshot(values) == (1, []), "The previous nickname still matched self after NICK")
            irc.send(conn, f":{renamed}!test@localhost PART {channel} :membership lost\r\n".encode())
            gap = wait_state(values, 2, 1)[0]
            receive(irc, conn, values, "while-parted")
            archive = Path(values["data_path"]) / "Archive.db"
            check([row[7] for row in rows(archive)] == before,
                  "Renamed self PART did not stop collection")
            irc.send(conn, f":{renamed}!test@localhost JOIN :{channel}\r\n".encode())
            closed = wait_state(values, 1, 1)[0]
            check(closed[:3] == gap[:3] and closed[3] is not None, "Renamed self JOIN did not close its gap")
            after = [f"({renamed}) after-nick", f"{accepted} after rename"]
            for message in after:
                receive(irc, conn, values, message)
            check([row[7] for row in rows(archive)] == before + after,
                  "Confirmed NICK lost or duplicated messages")
            with closing(sqlite3.connect(archive)) as db:
                mentions = [text for text, in db.execute("SELECT message FROM Log WHERE mention=1 ORDER BY idx")]
                check(mentions == matches + [after[0]], (mapping, mentions))
            check(len(irc.connections) == 1, "Nickname confirmation replaced the live connection")
    finally:
        irc.close()
    print(f"PASS: {mapping} server-assigned nickname, self JOIN/NICK/PART and durable collection gap")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-identity-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for mapping, accepted, rejected, renamed in (
                ("ascii", "ARCHIVE[bOT]\\^", "Archive{Bot}|~", "nEXT[bOT]\\^"),
                ("rfc1459", "ARCHIVE{bOT}|~", "Unrelated", "nEXT{bOT}|~"),
                ("strict-rfc1459", "ARCHIVE{bOT}|^", "Archive{Bot}|~", "nEXT{bOT}|^"),
                ("rfc1459-strict", "ARCHIVE{bOT}|^", "Archive{Bot}|~", "nEXT{bOT}|^"),
                ("unknown", "Archive[Bot]\\^", "ARCHIVE[Bot]\\^", "Next[Bot]\\^")):
            directory = root / mapping
            directory.mkdir()
            identity_case(args.executable.resolve(), directory, root, mapping, accepted, rejected, renamed)


if __name__ == "__main__":
    main()
