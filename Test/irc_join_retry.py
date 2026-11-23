"""Verify delayed transient JOIN retries, permanent refusal and cancellation."""

import argparse
from pathlib import Path
import socket
import tempfile
import time

from stage1_integration import LocalIrc, check, signal_child
from stage2_integration import eventually, ping, rows
from stage3_auth import certificate
from stage5_collection import RecoveryIrc, application, prepare, receive, snapshot, wait_state


class MembershipIrc(RecoveryIrc):
    def __init__(self, plan=()):
        self.plan = list(plan)
        self.requests = []
        super().__init__()

    def send(self, conn, data):
        if data.startswith(b":Collector!") and b" JOIN " in data:
            with self.changed:
                self.requests.append(time.monotonic())
                outcome = self.plan.pop(0) if self.plan else "join"
                self.changed.notify_all()
            if outcome == "hold":
                return
            if outcome != "join":
                channel = data.decode().split(" JOIN ", 1)[1].strip().lstrip(":")
                data = f":local {outcome} Collector {channel} :Join refused\r\n".encode()
            LocalIrc.send(self, conn, data)
            return
        super().send(conn, data)

    def confirm(self, conn, channel):
        LocalIrc.send(self, conn, f":cOLLECTOR!test@localhost JOIN :{channel}\r\n".encode())

    def wait_requests(self, count):
        eventually(lambda: len(self.requests) >= count, f"Expected {count} JOIN requests, got {len(self.requests)}", timeout=10)


def transient_case(executable, directory, certificates):
    irc = MembershipIrc(("471", "437", "hold"))
    values = prepare(executable, directory, irc, certificates)
    channel = values["irc_channel"]
    try:
        with application(executable, directory, values):
            irc.wait_requests(1)
            conn = irc.connections[-1]
            ping(irc, conn, "Collector", "first-refusal")
            check(snapshot(values) == (0, []), "A refusal before first membership created an interruption")
            # Duplicate refusal notifications must retain one delayed retry.
            irc.send(conn, (f":local 471 Collector {channel} :Duplicate refusal\r\n" * 3).encode())
            irc.wait_requests(3)
            check(all(2.5 <= later - earlier <= 5 for earlier, later in zip(irc.requests, irc.requests[1:])),
                  f"JOIN retries were immediate, duplicated or postponed: {irc.requests}")
            check(snapshot(values) == (0, []) and len(irc.connections) == 1,
                  "Transient JOIN refusal changed first-join state or replaced the connection")
            irc.confirm(conn, channel)
            wait_state(values, 1, 0)
            time.sleep(3.3)
            check(len(irc.requests) == 3, "A JOIN request still in flight was duplicated")
            receive(irc, conn, values, "D")
            check([row[7] for row in rows(Path(values["data_path"]) / "Archive.db")] == ["D"], "First JOIN recovery duplicated D")
    finally:
        irc.close()
    print("PASS: 471/437 delayed JOIN retry on one connection, duplicate refusals and first-join state")


def cancellation_case(executable, directory, certificates):
    irc = MembershipIrc(("471",))
    values = prepare(executable, directory, irc, certificates)
    channel = values["irc_channel"]
    try:
        with application(executable, directory, values) as process:
            irc.wait_requests(1)
            conn = irc.connections[-1]
            ping(irc, conn, "Collector", "cancel-on-join")
            check(snapshot(values) == (0, []), "Initial refusal started collection")
            irc.confirm(conn, channel)
            wait_state(values, 1, 0)
            time.sleep(3.3)
            check(len(irc.requests) == 1, "Confirmed JOIN did not cancel a pending retry")
            irc.plan = ["471"]
            irc.send(conn, b"ERROR :connection lost\r\n")
            irc.wait_requests(2)
            wait_state(values, 2, 1)
            irc.send(irc.connections[-1], b"ERROR :second connection lost\r\n")
            irc.wait_requests(3)
            wait_state(values, 1, 1)
            time.sleep(3.3)
            check(len(irc.requests) == 3 and len(irc.connections) == 3,
                  "A JOIN retry survived transport close and affected a replacement connection")
            irc.plan = ["471"]
            irc.send(irc.connections[-1], b"ERROR :pending shutdown\r\n")
            irc.wait_requests(4)
            ping(irc, irc.connections[-1], "Collector", "shutdown-with-retry")
            began = time.monotonic()
            signal_child(process.pid)
            process.wait(timeout=3)
            check(time.monotonic() - began < 2, "Shutdown waited for a JOIN retry timer")
            check(len(irc.requests) == 4, "Shutdown emitted an additional JOIN")
    finally:
        irc.close()
    print("PASS: own JOIN, transport close and shutdown cancel pending JOIN retry timers")


def denial_case(executable, directory, certificates):
    irc = MembershipIrc(("hold",))
    values = prepare(executable, directory, irc, certificates)
    channel = values["irc_channel"]
    try:
        with application(executable, directory, values):
            irc.wait_requests(1)
            conn = irc.connections[-1]
            # A permanent denial also cancels a transient retry already waiting.
            irc.send(conn, (f":local 471 Collector {channel} :Temporarily full\r\n"
                            f":local 474 Collector {channel} :Banned\r\n"
                            f":local 474 Collector {channel} :Banned again\r\n").encode())
            ping(irc, conn, "Collector", "permanent-denial")
            time.sleep(3.3)
            check(len(irc.requests) == 1 and len(irc.connections) == 1,
                  "A permanent JOIN denial retried aggressively")
            check(snapshot(values) == (0, []), "A denial before first membership created an interruption")
    finally:
        irc.close()
    print("PASS: permanent JOIN denial preserves initial waiting state and cancels automatic retry")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-join-retry-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        for name, run in (("transient", transient_case), ("denial", denial_case),
                          ("cancellation", cancellation_case)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)


if __name__ == "__main__":
    main()
