"""Exercise delayed IRC retries, re-entry, nickname refusal and pending-retry shutdown."""

import argparse
from pathlib import Path
import socket
import ssl
import tempfile
import time

from channel_routing import response_json
from stage1_integration import check, signal_child
from stage2_integration import eventually, ping, rows
from stage3_auth import certificate, login, request
from stage5_collection import (RecoveryIrc, application, prepare, receive, snapshot,
                               wait_state)


def output(process):
    return b"".join(process.fixture_output).decode(errors="replace")


def wait_https():
    def ready():
        try:
            return request(path="/login")[0] == 200
        except OSError:
            return False
    eventually(ready, "HTTPS did not start independently of IRC")


def profile_status(cookie, key):
    states = response_json(cookie, "/unread")["server_names"]
    return next(row for row in states if row["key"] == key)


def expect_status(cookie, key, expected, diagnostic=""):
    row = {}

    def matches():
        nonlocal row
        row = profile_status(cookie, key)
        return (row["connection_state"] == expected
                and row["desired_connection"] == (expected != "stopped")
                and diagnostic.lower() in row["connection_diagnostic"].lower())

    eventually(matches, f"Missing {expected} status or {diagnostic!r} diagnostic")
    return row


def joins(irc, values):
    return sum(nick == values["irc_nickname"] and line == f"JOIN :{values['irc_channel']}" for nick, line in irc.frames)


def late_server_case(executable, directory, certificates):
    irc = RecoveryIrc(hold_joins=True)
    values = prepare(executable, directory, irc, certificates)
    irc.pause()
    try:
        with application(executable, directory, values) as process:
            wait_https()
            began = time.monotonic()
            eventually(lambda: output(process).count("server connection could not be established") >= 2,
                       "Initial connection failure was not retried", timeout=9)
            expect_status(login(values), values["irc_server_name"], "waiting_to_retry", "connect")
            check(time.monotonic() - began >= 2.5, "Connection retries were not delayed")
            check(snapshot(values) == (0, []), "An initial failure was confused with interrupted collection")
            irc.resume()
            irc.wait("Collector", f"JOIN :{values['irc_channel']}")
            conn = irc.connections[-1]
            ping(irc, conn, "Collector", "late-before-own-join")
            check(snapshot(values) == (0, []), "Registration without own JOIN began collection")
            irc.release_joins()
            wait_state(values, 1, 0)
            receive(irc, conn, values, "D")
            time.sleep(3.3)
            check(len(irc.connections) == 1 and joins(irc, values) == 1, "Recovery opened duplicate connections or JOINs")
            check([row[7] for row in rows(Path(values["data_path"]) / "Archive.db")] == ["D"], "D was not collected exactly once")
            ping(irc, conn, "Collector", "after-late-recovery")
    finally:
        irc.close()
    print("PASS: delayed initial TCP retries, late server, own JOIN gate, one connection/JOIN and one D")


def outage_case(executable, directory, certificates, tls_context=None):
    irc = RecoveryIrc(tls_context=tls_context)
    values = prepare(executable, directory, irc, certificates)
    values["irc_tls"] = str(tls_context is not None).lower()
    if tls_context:
        values["irc_ca_file"] = str(certificates / "cert.pem")
    archive = Path(values["data_path"]) / "Archive.db"
    try:
        with application(executable, directory, values) as process:
            irc.wait("Collector", f"JOIN :{values['irc_channel']}")
            conn = irc.connections[-1]
            receive(irc, conn, values, "A")
            before = rows(archive)
            cookie = login(values)
            # Queue writes before transport loss to exercise read/write cancellation together.
            irc.send(conn, b"".join(f"PING :queued-{index}\r\n".encode() for index in range(128)))
            irc.pause()
            gap = wait_state(values, 2, 1)[0]
            check(gap[1] == before[-1][0] and gap[3:] == (None, 0), gap)
            status, _, body = request(path="/history", cookie=cookie)
            check(status == 200 and "<pre>A</pre>" in body, "Stored history became unavailable during IRC outage")
            eventually(lambda: "server connection could not be established" in output(process), "Dropped connection was not retried")
            check(snapshot(values) == (2, [gap]), "Failed retries duplicated or changed the open interval")
            irc.hold_joins = True
            irc.resume()
            eventually(lambda: len(irc.connections) == 2 and joins(irc, values) == 2, "Client did not automatically rejoin", timeout=9)
            conn = irc.connections[-1]
            irc.send(conn, f":Other!test@localhost JOIN :{values['irc_channel']}\r\n".encode())
            ping(irc, conn, "Collector", "recovery-before-own-join")
            check(snapshot(values) == (2, [gap]), "Other participant or registration closed the interval")
            irc.release_joins()
            closed = wait_state(values, 1, 1)[0]
            check(closed[:3] == gap[:3] and closed[3] is not None, closed)
            receive(irc, conn, values, "D")
            time.sleep(3.3)
            check(len(irc.connections) == 2 and joins(irc, values) == 2, "Re-entry left a duplicate retry active")
            check(rows(archive)[:1] == before and [row[7] for row in rows(archive)] == ["A", "D"],
                  "Re-entry lost or duplicated messages")
            ping(irc, conn, "Collector", "after-automatic-reentry")
            irc.pause()
            wait_state(values, 2, 2)
            started_shutdown = time.monotonic()
            signal_child(process.pid)
            process.wait(timeout=3)
            check(time.monotonic() - started_shutdown < 2, "Shutdown waited for the retry delay")
            count = len(irc.connections)
            irc.resume()
            time.sleep(3.3)
            check(len(irc.connections) == count, "A cancelled retry connected after process shutdown")
    finally:
        irc.close()
    print(f"PASS: {'TLS' if tls_context else 'TCP'} transport/write cancellation, outage history, one re-entry/gap/D, failed retry and pending-retry shutdown")


class StalledIrc(RecoveryIrc):
    def accept(self):
        # Keep the first transport open without replying to TLS or IRC registration.
        conn, _ = self.listener.accept()
        self.connections.append(conn)
        super().accept()


class DroppedHandshake(RecoveryIrc):
    def read(self, conn):
        conn.recv(1)
        conn.close()


def interrupted_tls(executable, directory, certificates):
    irc = DroppedHandshake()
    values = prepare(executable, directory, irc, certificates)
    values.update(irc_tls="true", irc_ca_file=str(certificates / "cert.pem"))
    try:
        with application(executable, directory, values):
            wait_https()
            expect_status(login(values), values["irc_server_name"], "waiting_to_retry", "TLS")
            eventually(lambda: len(irc.connections) >= 2, "Interrupted handshake did not retry")
    finally:
        irc.close()
    print("PASS: transport loss during a TLS handshake retries automatically")


def stalled_case(executable, directory, certificates, tls_context):
    irc = StalledIrc(tls_context=tls_context)
    values = prepare(executable, directory, irc, certificates)
    values.update(irc_connect_timeout_sec="1", irc_tls=str(tls_context is not None).lower())
    if tls_context:
        values["irc_ca_file"] = str(certificates / "cert.pem")
    try:
        with application(executable, directory, values) as process:
            wait_https()
            irc.wait("Collector", f"JOIN :{values['irc_channel']}")
            wait_state(values, 1, 0)
            check(len(irc.connections) == 2 and "IRC registration timed out" in output(process),
                  "Stalled attempt did not time out and recover")
            time.sleep(1.3)
            receive(irc, irc.connections[-1], values, "after-timeout")
            check(joins(irc, values) == 1 and len(rows(Path(values["data_path"]) / "Archive.db")) == 1,
                  "An expired deadline interrupted the registered replacement")
    finally:
        irc.close()
    print("PASS: automatic recovery from stalled " + ("TLS negotiation" if tls_context else "IRC registration"))


def nickname_case(executable, directory, certificates):
    irc = RecoveryIrc(reject_registrations=1)
    values = prepare(executable, directory, irc, certificates)
    try:
        with application(executable, directory, values):
            wait_https()
            expect_status(login(values), values["irc_server_name"], "needs_attention", "nick")
            time.sleep(3.3)
            check(len(irc.connections) == 1 and joins(irc, values) == 0, "Exhausted nicknames were retried")
            check(snapshot(values) == (0, []), "Refused registration started collection")
    finally:
        irc.close()
    print("PASS: exhausted nickname choices wait for the user and leave collection unopened")


def tls_identity_cases(executable, root, openssl):
    certs = root / "dns-certificate"
    certs.mkdir()
    certificate(certs, openssl, "DNS:localhost")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(certs / "cert.pem", certs / "key.pem")
    names = []
    context.set_servername_callback(lambda sock, name, ctx: names.append(name))
    for case, host in (("trusted", "localhost"), ("wrong-host", "127.0.0.1"), ("untrusted", "localhost")):
        directory = root / case
        directory.mkdir()
        irc = RecoveryIrc(tls_context=context)
        try:
            values = prepare(executable, directory, irc, root)
            values.update(irc_tls="true", irc_host=host)
            if case != "untrusted":
                values["irc_ca_file"] = str(certs / "cert.pem")
            with application(executable, directory, values) as process:
                wait_https()
                if case == "trusted":
                    irc.wait("Collector", f"JOIN :{values['irc_channel']}")
                    wait_state(values, 1, 0)
                else:
                    expect_status(login(values), values["irc_server_name"], "needs_attention", "certificate")
                    observed = len(names)
                    time.sleep(3.3)
                    check(len(names) == observed, "Rejected certificate was retried")
                    check(not irc.frames and snapshot(values) == (0, []), "Registration preceded TLS verification")
                check(names[-1] == (None if case == "wrong-host" else host), "Unexpected TLS server name")
        finally:
            irc.close()
    print("PASS: trusted DNS/SNI, IP mismatch and untrusted IRC certificates")


def resolve_case(executable, directory, certificates):
    irc = RecoveryIrc()
    values = prepare(executable, directory, irc, certificates)
    values["irc_host"] = "["  # Invalid hostname syntax fails locally, without a DNS server fixture.
    try:
        with application(executable, directory, values) as process:
            wait_https()
            eventually(lambda: output(process).count("server address could not be resolved") >= 2,
                       "Resolver errors were not retried", timeout=9)
            expect_status(login(values), values["irc_server_name"], "waiting_to_retry", "resolv")
            check(snapshot(values) == (0, []) and not irc.connections, "DNS failure started collection")
            started = time.monotonic()
            signal_child(process.pid)
            process.wait(timeout=3)
            check(time.monotonic() - started < 2, "Shutdown stalled after a resolver failure")
    finally:
        irc.close()
    print("PASS: asynchronous resolver failure keeps HTTPS available, retries and shuts down cleanly")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-stage5-retry-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        tls_context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls_context.load_cert_chain(root / "cert.pem", root / "key.pem")
        for name, run in (("late", late_server_case), ("outage", outage_case),
                          ("tls-outage", lambda exe, directory, certs: outage_case(exe, directory, certs, tls_context)),
                          ("stalled-registration", lambda exe, directory, certs: stalled_case(exe, directory, certs, None)),
                          ("stalled-tls", lambda exe, directory, certs: stalled_case(exe, directory, certs, tls_context)),
                          ("interrupted-tls", interrupted_tls),
                          ("nickname", nickname_case), ("resolver", resolve_case)):
            directory = root / name
            directory.mkdir()
            run(args.executable.resolve(), directory, root)
        tls_identity_cases(args.executable.resolve(), root, args.openssl)


if __name__ == "__main__":
    main()
