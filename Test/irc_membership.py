"""Verify durable KICK/PART boundaries and delayed channel membership recovery."""

import argparse
from pathlib import Path
import socket
import tempfile
import time

from stage1_integration import LocalIrc, check, signal_child
from stage2_integration import ping, rows
from stage3_auth import certificate
from stage5_collection import application, prepare, receive, snapshot, wait_state
from irc_join_retry import MembershipIrc


def membership_case(executable, directory, certificates):
    irc = MembershipIrc()
    values = prepare(executable, directory, irc, certificates, "#member[ship]")
    channel = values["irc_channel"]
    alias = "#MEMBER{SHIP}"
    archive = Path(values["data_path"]) / "Archive.db"
    try:
        with application(executable, directory, values):
            irc.wait_requests(1)
            conn = irc.connections[-1]
            receive(irc, conn, values, "A")
            irc.send(conn, f":Operator!test@localhost KICK {alias} Other :other participant\r\n".encode())
            ping(irc, conn, "Collector", "other-kick")
            check(snapshot(values) == (1, []), "Another participant's KICK stopped collection")
            for index, removal in enumerate((f":Operator!test@localhost KICK {alias} cOLLECTOR :removed",
                                             f":cOLLECTOR!test@localhost PART {alias} :membership lost")):
                irc.plan = ["hold"]
                began = time.monotonic()
                irc.send(conn, ((removal + "\r\n") * 3).encode())
                gap = wait_state(values, 2, index + 1)[-1]
                check(gap[3:] == (None, 0), gap)
                receive(irc, conn, values, f"ignored-{index}")
                check([row[7] for row in rows(archive)] == (["A"] if index == 0 else ["A", "D0"]),
                      "Messages were collected while absent from the channel")
                irc.wait_requests(index + 2)
                check(time.monotonic() - began >= 2.5, "Self removal retried JOIN without delay")
                check(snapshot(values)[1][-1] == gap, "A retry changed or duplicated the open gap")
                irc.confirm(conn, alias)
                closed = wait_state(values, 1, index + 1)[-1]
                check(closed[:3] == gap[:3] and closed[3] is not None, "Own JOIN did not close the original gap")
                receive(irc, conn, values, f"D{index}")
            # Confirmed own JOIN cancels a retry that has not fired yet.
            irc.send(conn, f":Collector!test@localhost PART {channel} :removed again\r\n".encode())
            wait_state(values, 2, 3)
            irc.confirm(conn, channel)
            wait_state(values, 1, 3)
            time.sleep(3.3)
            check(len(irc.requests) == 3 and len(irc.connections) == 1,
                  "A confirmed JOIN left a duplicate retry active")
            check([row[7] for row in rows(archive)] == ["A", "D0", "D1"], "Recovery changed message count or order")
    finally:
        irc.close()
    print("PASS: canonical KICK/self PART stop collection, one anchored gap and delayed rejoin, confirmed JOIN cancels timer")


def denial_case(executable, directory, certificates):
    irc = MembershipIrc()
    values = prepare(executable, directory, irc, certificates)
    channel = values["irc_channel"]
    try:
        with application(executable, directory, values):
            irc.wait_requests(1)
            conn = irc.connections[-1]
            receive(irc, conn, values, "A")
            irc.plan = ["474"]
            irc.send(conn, f":Operator!test@localhost KICK {channel} Collector :banned\r\n".encode())
            gap = wait_state(values, 2, 1)[0]
            irc.wait_requests(2)
            ping(irc, conn, "Collector", "permanent-denial")
            expected = (2, [gap])
            check(snapshot(values) == expected, "Permission denial changed collection boundaries")
            time.sleep(3.3)
            check(len(irc.requests) == 2, "A permanent JOIN denial retried aggressively")
            check(len(irc.connections) == 1 and snapshot(values) == expected, "Permanent denial caused reconnects or extra gaps")
    finally:
        irc.close()
    print("PASS: permanent JOIN denial after membership keeps the open gap and stops automatic retries")


def exact_mapping_case(executable, directory, certificates):
    irc = MembershipIrc(("hold",))
    values = prepare(executable, directory, irc, certificates, "#member")
    channel = values["irc_channel"]
    archive = Path(values["data_path"]) / "Archive.db"
    try:
        with application(executable, directory, values):
            irc.wait_requests(1)
            conn = irc.connections[-1]
            irc.send(conn, b":local 005 Collector CASEMAPPING=unknown :supported\r\n"
                     b":Collector!test@localhost JOIN :#MEMBER\r\n")
            ping(irc, conn, "Collector", "distinct-channel")
            check(snapshot(values) == (0, []), "Unknown CASEMAPPING merged different channel spellings")
            LocalIrc.send(irc, conn, f":Collector!test@localhost JOIN :{channel}\r\n".encode())
            wait_state(values, 1, 0)
            receive(irc, conn, values, "A")
            irc.plan = ["hold"]
            irc.send(conn, f":Operator!test@localhost KICK {channel} Collector :removed\r\n".encode())
            gap = wait_state(values, 2, 1)[0]
            receive(irc, conn, values, "ignored")
            check([row[7] for row in rows(archive)] == ["A"], "A distinct channel displaced tracked membership")
            irc.wait_requests(2)
            LocalIrc.send(irc, conn, f":Collector!test@localhost JOIN :{channel}\r\n".encode())
            closed = wait_state(values, 1, 1)[0]
            check(closed[:3] == gap[:3] and closed[3] is not None, "Exact-key membership recovery lost its gap")
            receive(irc, conn, values, "D")
            check([row[7] for row in rows(archive)] == ["A", "D"], "Exact-key recovery lost or duplicated messages")
    finally:
        irc.close()
    print("PASS: unknown CASEMAPPING keeps case-distinct channel memberships and their KICK/gap/rejoin state")


def cancellation_case(executable, directory, certificates):
    irc = MembershipIrc()
    values = prepare(executable, directory, irc, certificates)
    channel = values["irc_channel"]
    try:
        with application(executable, directory, values) as process:
            irc.wait_requests(1)
            conn = irc.connections[-1]
            wait_state(values, 1, 0)
            irc.send(conn, f":Collector!test@localhost PART {channel} :removed\r\nERROR :connection lost\r\n".encode())
            wait_state(values, 2, 1)
            irc.wait_requests(2)
            wait_state(values, 1, 1)
            time.sleep(3.3)
            check(len(irc.connections) == 2 and len(irc.requests) == 2, "A stale membership retry survived connection close")
            conn = irc.connections[-1]
            irc.send(conn, f":Collector!test@localhost PART {channel} :pending shutdown\r\n".encode())
            wait_state(values, 2, 2)
            began = time.monotonic()
            signal_child(process.pid)
            process.wait(timeout=3)
            check(time.monotonic() - began < 2, "Shutdown waited for a JOIN retry timer")
            time.sleep(3.3)
            check(len(irc.requests) == 2, "Shutdown emitted a pending membership retry")
    finally:
        irc.close()
    print("PASS: connection replacement and shutdown cancel pending membership retries")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-membership-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        from members_wss import lifecycle_case
        for name, run in (("roster-lifecycle", lifecycle_case), ("membership", membership_case),
                          ("denied-rejoin", denial_case), ("exact-mapping", exact_mapping_case),
                          ("cancellation", cancellation_case)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)


if __name__ == "__main__":
    main()
