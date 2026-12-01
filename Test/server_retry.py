"""Exercise one-shot web retries on a busy account with independent local IRC endpoints."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, suppress
import os
from pathlib import Path
import socket
import sqlite3
import ssl
import subprocess
import tempfile
import time

from fixture_sql import connect_archive
from channel_part import state
from channel_routing import response_json
from multiple_servers import Network, add_profile, join_dev, send_message
from server_connections import checked_control
from server_status import RegistrationIrc, edit
from stage1_integration import certificate, check
from stage1_send import Peer, csrf
from stage2_integration import eventually
from stage3_auth import login, request, sign_out
from stage3_history import prepare
from stage3_setup import PASSWORD
from stage5_collection import RecoveryIrc, application
from stage5_reconnect import expect_status, wait_https


def retry(cookie, token, key, failure):
    return request("POST", "/server/retry", dict(csrf=token, server=key, retry_token=failure), cookie)


def submit_retry(cookie, token, key, failure):
    status, headers, body = retry(cookie, token, key, failure)
    check(status == 303 and headers.get("Location") == "/servers", (status, body))


def double_retry(sessions, key, failure):
    with ThreadPoolExecutor(max_workers=2) as pool:
        submitted = [pool.submit(submit_retry, cookie, token, key, failure) for cookie, token in sessions]
        for future in submitted:
            future.result()


def retry_profile(executable, directory, certs, browser_channel):
    with closing(RegistrationIrc()) as a, closing(Network()) as b:
        a.hold = False
        values = prepare(executable, directory, a, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        key = values["irc_server_name"]
        with application(executable, directory, values):
            wait_https()
            cookies = [login(values), login(values)]
            sessions = [(cookie, csrf(cookie)) for cookie in cookies]
            cookie, token = sessions[0]
            expect_status(cookie, key, "connected")
            private = join_dev(cookie, token, key, a.secret)
            state(cookie, private, "Joined")
            other = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, other, "connect")
            expect_status(cookie, other, "connected")
            channel_b = join_dev(cookie, token, other, "other-key")
            state(cookie, channel_b, "Joined")

            edit(cookie, token, key, a.port, "DeniedNick")
            a.connections[0].shutdown(socket.SHUT_RDWR)
            waiting = expect_status(cookie, key, "waiting_to_retry")["retry_token"]
            revoked = login(values)
            revoked_token = csrf(revoked)
            sign_out(revoked)
            check(retry(revoked, revoked_token, key, waiting)[0] == 401, "Revoked session retried")
            check(retry(cookie, "incorrect", key, waiting)[0] == 403, "Retry accepted invalid CSRF")
            check(retry(cookie, token, "unknown", waiting)[0] == 404, "Retry accepted unknown profile")
            double_retry(sessions, key, waiting)
            a.wait("DeniedNick", "NICK :DeniedNick", timeout=1.5)
            denied = expect_status(cookie, key, "needs_attention")["retry_token"]
            check(waiting and denied and waiting != denied, "Failure token did not advance")
            submit_retry(cookie, token, key, waiting)
            time.sleep(3.4)
            check(len(a.connections) == 2, "Repeated Retry or superseded timer reopened a connection")

            edit(cookie, token, key, a.port, "RestoredNick")
            if browser_channel:
                env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
                subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser_channel, key, other],
                               env=env, check=True, timeout=40)
            else:
                double_retry(sessions, key, denied)
            expect_status(cookie, key, "connected")
            state(cookie, private, "Joined")
            joins = [line for nick, line in a.frames if nick == "RestoredNick" and line.startswith("JOIN ")]
            check(sorted(joins) == sorted(["JOIN :#send", "JOIN #dev :" + a.secret])
                  and len(a.connections) == 3, "Retry duplicated a connection or lost a keyed membership")

            a.hold = True
            with closing(Peer(b, "#dev")) as peer:
                gap_updates = "/updates?after=0&revision=0&conversation="
                earlier_gaps = {gap["id"] for gap in response_json(cookie, gap_updates + private)["gaps"]}
                a.connections[-1].shutdown(socket.SHUT_RDWR)
                waiting = expect_status(cookie, key, "waiting_to_retry")["retry_token"]
                submit_retry(cookie, token, key, waiting)
                held = a.held.get(timeout=2)
                expect_status(cookie, key, "connecting")
                outcome = send_message(cookie, token, channel_b, "outgoing on healthy B")
                peer.send("incoming on healthy B")
                eventually(lambda: any("outgoing on healthy B" in line for line in peer.transcript)
                           and response_json(cookie, outcome)["state"] == "sent"
                           and "incoming on healthy B" in request(path=f"/history?conversation={channel_b}", cookie=cookie)[2],
                           "B did not exchange messages during A's retry")
                check(any(gap["id"] not in earlier_gaps for gap in response_json(cookie, gap_updates + private)["gaps"])
                      and not response_json(cookie, gap_updates + channel_b)["gaps"], "A's interruption was not isolated")
                checked_control(cookie, token, key, "stop")
            expect_status(cookie, key, "stopped")
            with suppress(OSError):
                a.welcome(held)
            submit_retry(cookie, token, key, waiting)
            time.sleep(3.4)
            check(len(a.connections) == 4 and len(b.connections) == 2, "A delayed retry or Stop disturbed a connection")
            expect_status(cookie, other, "connected")
        a.hold = False
        with a.changed:
            a.frames.clear()
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            expect_status(cookie, key, "stopped")
            expect_status(cookie, other, "connected")
            state(cookie, channel_b, "Joined")
            check(len(a.connections) == 4 and len(b.connections) == 3, "Restart replayed a canceled choice")
            token = csrf(cookie)
            checked_control(cookie, token, key, "connect")
            state(cookie, private, "Joined")
            a.wait("RestoredNick", "JOIN #dev :" + a.secret)
            edit(cookie, token, key, a.port, "DeniedNick")
            a.connections[-1].shutdown(socket.SHUT_RDWR)
            fresh = expect_status(cookie, key, "needs_attention", "nick")["retry_token"]
            submit_retry(cookie, token, key, denied)
            check(expect_status(cookie, key, "needs_attention")["retry_token"] == fresh and len(a.connections) == 6,
                  "A Retry from an earlier process applied to a new failure")
            edit(cookie, token, key, a.port, "CorrectedNick")
            submit_retry(cookie, token, key, fresh)
            state(cookie, private, "Joined")
            a.wait("CorrectedNick", "JOIN #dev :" + a.secret)
            expect_status(cookie, other, "connected")
    print("PASS: concurrent, stale and canceled retries, corrected nickname and exactly one keyed rejoin")


def corrected_trust(executable, directory, certs):
    certificate(directory, "openssl")
    bundle = directory / "repairable-ca.pem"
    bundle.write_bytes((directory / "cert.pem").read_bytes())
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(certs / "cert.pem", certs / "key.pem")
    with closing(RecoveryIrc(tls_context=tls)) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        values.update(irc_tls="true", irc_ca_file=str(bundle))
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            key = values["irc_server_name"]
            failure = expect_status(cookie, key, "needs_attention", "certificate")["retry_token"]
            bundle.write_bytes((certs / "cert.pem").read_bytes())
            submit_retry(cookie, csrf(cookie), key, failure)
            expect_status(cookie, key, "connected")
            irc.wait("Collector", "JOIN :#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with closing(connect_archive(archive)) as db, db:
            db.execute("UPDATE ServerProfile SET nickname='' WHERE serverName=?", (key,))
        with application(executable, directory, values):
            wait_https()
            cookie = login(values)
            token = csrf(cookie)
            missing = expect_status(cookie, key, "needs_attention", "nick")["retry_token"]
            submit_retry(cookie, token, key, missing)
            again = expect_status(cookie, key, "needs_attention", "nick")["retry_token"]
            check(again != missing and len(irc.connections) == 1, "Retry registered with an empty saved nickname")
            edit(cookie, token, key, irc.port, "FixedNick", tls=True)
            submit_retry(cookie, token, key, again)
            irc.wait("FixedNick", "JOIN :#send")
            expect_status(cookie, key, "connected")
    print("PASS: Retry reloads a corrected trust bundle and completes verified TLS registration")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-retry-") as temp:
        root = Path(temp)
        certificate(root, "openssl")
        for name in ("profiles", "trust"):
            (root / name).mkdir()
        retry_profile(args.executable.resolve(), root / "profiles", root, args.browser_channel)
        corrected_trust(args.executable.resolve(), root / "trust", root)
