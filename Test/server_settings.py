"""Check that changes to a saved endpoint take effect on its next IRC attempt."""

import argparse
from contextlib import closing, ExitStack
import os
from pathlib import Path
import socket
import sqlite3
import ssl
import tempfile
import threading
from unittest.mock import patch

from fixture_sql import connect_archive
from channel_join import available
from channel_routing import response_json
from channel_part import state
from channel_unread import acknowledge, row_id
from multiple_servers import Network, add_profile, join_dev, unread
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, web_server
from stage3_history import prepare


def saved_endpoint(archive, key):
    with closing(connect_archive(archive)) as db:
        return db.execute('SELECT host,port,tls,nickname FROM ServerProfile WHERE serverName=?', (key,)).fetchone()


def edit_profile(executable, directory):
    with ExitStack() as stack:
        root, old, new = [stack.enter_context(closing(Network())) for _ in range(3)]
        new.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        new.context.load_cert_chain(directory / "cert.pem", directory / "key.pem")
        handshaking, release = threading.Event(), threading.Event()

        def hold_handshake(sock, name, context):
            handshaking.set()
            release.wait(timeout=8)

        new.context.set_servername_callback(hold_handshake)
        stack.enter_context(patch.dict(os.environ, SSL_CERT_FILE=str(directory / "cert.pem")))
        values = prepare(executable, directory, root, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, root, values):
            cookie = login(values)
            token = csrf(cookie)
            key = add_profile(cookie, token, old.port, archive)
            checked_control(cookie, token, key, "connect")
            old.wait_registered("OtherNick")
            channel = join_dev(cookie, token, key, "join-key")
            state(cookie, channel, "Joined")
            conn = old.connections[0]
            old.send(conn, b":Peer!p@local PRIVMSG #dev :before endpoint edit\r\n")
            ping(old, conn, "OtherNick", "before-edit")
            boundary = row_id(archive, "before endpoint edit")
            check(acknowledge(cookie, token, channel, boundary)[0] == 200, "Bookmark read failed")
            page = request(path="/servers", cookie=cookie)[2]
            check('action="/server/edit"' in page and "next connection attempt" in page.lower(), "Missing edit guidance")
            form = dict(csrf=token, server=key, host="localhost", port=str(new.port), tls="1", nickname="NewNick")

            def post(fields):
                return request("POST", "/server/edit", fields, cookie)

            # Both forms were opened before either save, without an intervening browser poll.
            original = dict(original_host="127.0.0.1", original_port=str(old.port), original_tls="0",
                            original_nickname="OtherNick")
            stale = dict(csrf=token, server=key, host="127.0.0.1", port=str(old.port), nickname="OtherNick", **original)
            check(post(dict(stale, port=str(new.port)))[0] == 303, "First edit failed")
            check(post(dict(stale, nickname="SecondNick"))[0] == 303, "Independent stale edit failed")
            check(saved_endpoint(archive, key) == ("127.0.0.1", new.port, 0, "SecondNick"), "Stale edit reverted port")
            check(post(dict(stale, nickname="ThirdNick", tls="1"))[0] == 409, "Conflicting stale edit accepted")
            check(saved_endpoint(archive, key) == ("127.0.0.1", new.port, 0, "SecondNick"), "Partial conflict write")
            check(post(dict(csrf=token, server=key, host="127.0.0.1", port=str(old.port),
                            nickname="OtherNick"))[0] == 303, "Could not restore test settings")

            check(request("POST", "/server/edit", form)[0] == 401, "Signed-out edit accepted")
            for changes, expected in ((dict(csrf="wrong"), 403), (dict(server="unknown"), 404),
                                      (dict(port="bad"), 400), (dict(nickname="bad nick"), 400)):
                check(post(dict(form, **changes))[0] == expected, "Invalid edit accepted")
            check(saved_endpoint(archive, key) == ("127.0.0.1", old.port, 0, "OtherNick"), "Rejected edit changed part of the profile")
            with closing(connect_archive(archive)) as db:
                db.execute("CREATE TRIGGER reject_endpoint BEFORE UPDATE OF host ON ServerProfile BEGIN SELECT RAISE(ABORT,'simulate unavailable storage'); END")
            check(post(form)[0] == 503, "Unstored endpoint reported success")
            with closing(connect_archive(archive)) as db:
                db.execute("DROP TRIGGER reject_endpoint")
            check(saved_endpoint(archive, key) == ("127.0.0.1", old.port, 0, "OtherNick"), "Failed write changed the profile")
            initial_password, next_password = os.urandom(16).hex(), os.urandom(16).hex()
            status, headers, body = post(dict(form, server_password=initial_password, password_revision=""))
            check(status == 303 and headers.get("Location") == "/servers", (status, body))
            check(saved_endpoint(archive, key) == ("localhost", new.port, 1, "NewNick"), "Edit did not persist all fields")
            ping(old, conn, "OtherNick", "still-connected")
            check(available(cookie, channel) and not new.connections, "Edit disturbed the established connection")
            checked_control(cookie, token, key, "stop")
            checked_control(cookie, token, key, "connect")
            check(handshaking.wait(6), "New endpoint did not receive the TLS handshake")
            try:
                profiles = response_json(cookie, "/unread?settings=1")["server_names"]
                revision = next(profile["password_revision"] for profile in profiles if profile["key"] == key)
                check(post(dict(form, nickname="FollowingNick", server_password=next_password,
                                password_revision=revision))[0] == 303, "Edit during TLS handshake failed")
            finally:
                release.set()
            new.wait("NewNick", "JOIN #dev :join-key")
            check([line for _, line in new.frames if line.startswith("PASS ")] == ["PASS :" + initial_password],
                  "An edit changed credentials on an in-flight TLS attempt")
            state(cookie, channel, "Joined")
            bookmark = "/history?conversation=" + channel
            check("before endpoint edit" in request(path=bookmark, cookie=cookie)[2]
                  and unread(cookie)[channel]["read_position"] == boundary, "Edit broke the bookmark or read position")

            # Change settings while the retry timer is armed, after the TLS transport closes.
            new.connections[0].shutdown(socket.SHUT_RDWR)
            eventually(lambda: not available(cookie, channel), "Disconnect was not observed")
            retry = dict(csrf=token, server=key, host="127.0.0.1", port=str(old.port), nickname="RetryNick")
            check(post(retry)[0] == 303, "Retry edit failed")
            old.wait("RetryNick", "JOIN #dev :join-key", timeout=10)
            check([line for _, line in old.frames if line.startswith("PASS ")] == ["PASS :" + next_password],
                  "Automatic retry did not use the new password")
            check(len(new.connections) == 1, "Automatic retry re-used the obsolete endpoint")
            check(post(dict(form, port="0"))[0] == 400, "Invalid edit reported success")
        with old.changed:
            old.frames.clear()
        with web_server(executable, directory, root, values):
            old.wait("RetryNick", "JOIN #dev :join-key")
            cookie = login(values)
            check(saved_endpoint(archive, key) == ("127.0.0.1", old.port, 0, "RetryNick"), "Failed edit survived restart")
            check("before endpoint edit" in request(path=bookmark, cookie=cookie)[2]
                  and unread(cookie)[channel]["read_position"] == boundary, "Restart lost edited profile history")
    print("PASS: validated endpoint changes, active transport retained, TLS reconnect, automatic retry and stable bookmark")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-edit-profile-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        edit_profile(args.executable.resolve(), directory)
