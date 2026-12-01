"""Exercise HTTPS sign-in and session invalidation with loopback-only fixtures."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager
import http.client
from pathlib import Path
import re
import socket
import sqlite3
import ssl
import subprocess
import tempfile
import threading
import time
from urllib.parse import urlencode

from stage1_integration import certificate, check, config_text, launch, signal_child, write_config
from stage2_integration import MappingIrc, eventually, ping, rows, sender
from stage3_setup import PASSWORD, accounts, setup


COOKIE_NAME = "__Host-SudaGureumSession"
PROTECTED_ASSETS = ("/channels.js", "/history.js", "/history.css")


def request(method="GET", path="/", body=None, cookie=None, content_type=None):
    headers = {"Connection": "close"}
    if cookie is not None:
        headers["Cookie"] = cookie
    if isinstance(body, dict):
        body = urlencode(body)
        content_type = "application/x-www-form-urlencoded; charset=UTF-8"
    if content_type:
        headers["Content-Type"] = content_type
    connection = http.client.HTTPSConnection("127.0.0.1", 44444, timeout=8,
                                              context=ssl._create_unverified_context())
    try:
        connection.request(method, path, body=body, headers=headers)
        response = connection.getresponse()
        date = response.getheader("Date", "")
        check(re.fullmatch(r"(?:Mon|Tue|Wed|Thu|Fri|Sat|Sun), [0-9]{2} "
                           r"(?:Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) "
                           r"[0-9]{4} [0-9]{2}:[0-9]{2}:[0-9]{2} GMT", date) is not None,
              f"Invalid HTTP Date header: {date!r}")
        return response.status, dict(response.getheaders()), response.read().decode("utf-8")
    finally:
        connection.close()


def login(values, password=PASSWORD, cookie=None):
    status, headers, body = request("POST", "/login", {"user_id": values["user_id"], "password": password}, cookie)
    check(status == 303 and headers.get("Location") == "/", (status, headers, body))
    issued = headers.get("Set-Cookie", "")
    check(re.fullmatch(re.escape(COOKIE_NAME) + r"=[0-9a-f]{64}; Path=/; Secure; HttpOnly; SameSite=Strict", issued),
          issued)
    check(headers.get("Cache-Control") == "no-store", headers)
    return issued.split(";")[0]


@contextmanager
def web_server(executable, directory, irc, values, *, config_directory=None):
    config = (config_directory or directory) / "test.conf"
    write_config(config, values)
    connection_index = len(irc.connections)
    with irc.changed:
        irc.frames.clear()
    process = launch(executable, config, directory)
    chunks = []
    reader = threading.Thread(target=lambda: chunks.append(process.stdout.read()), daemon=True)
    reader.start()
    try:
        irc.wait(values["irc_nickname"], f"JOIN :{values['irc_channel']}")
        yield irc.connections[connection_index]
    finally:
        if process.poll() is None:
            signal_child(process.pid)
        stalled = False
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            stalled = True
        reader.join(timeout=3)
        process.stdout.close()
        output = b"".join(chunks).decode(errors="replace")
        (directory / "last-output.txt").write_text(output, encoding="utf-8")
        check(not stalled, "Shutdown stalled\n" + output)
        check(process.returncode == 0, output)


def signed_in(cookie):
    status, headers, body = request(cookie=cookie)
    check(headers.get("Cache-Control") == "no-store", headers)
    return status == 200 and 'action="/logout"' in body


def sign_out(cookie):
    status, headers, body = request("POST", "/logout", cookie=cookie)
    check(status == 303 and headers.get("Location") == "/login" and
          headers.get("Set-Cookie") == COOKIE_NAME + "=; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=0",
          (status, headers, body))


def session_probe(cookie, expected):
    status, headers, body = request(path="/session", cookie=cookie)
    check(status == expected and body == "" and headers.get("Content-Type") == "text/html; charset=UTF-8" and
          headers.get("Cache-Control") == "no-store" and "Set-Cookie" not in headers, (status, headers, body))


def auth_case(executable, directory, openssl):
    certificate(directory, openssl)
    irc = MappingIrc()
    values = config_text(directory, irc.port, False, "Collector", "#test")
    write_config(directory / "test.conf", values)
    check(setup(executable, directory, PASSWORD + "\n" + PASSWORD + "\n").returncode == 0, "Setup failed")
    original_hash = accounts(directory)[0][1]
    try:
        with web_server(executable, directory, irc, values) as conn:
            check(not signed_in(None), "Anonymous root was authenticated")
            for user_id, password in ((values["user_id"], "wrong"), ("missing", PASSWORD),
                                      (values["user_id"], ""), ("", PASSWORD),
                                      ("x" * 257, PASSWORD), (values["user_id"], "x" * 4097)):
                status, headers, body = request("POST", "/login", {"user_id": user_id, "password": password})
                check(status == 401 and "Set-Cookie" not in headers and "Incorrect" in body, (status, headers, body))
                check(PASSWORD not in body, "Password leaked into HTML")
            for body in ("", "user_id=owner", "user_id=x&password=y&password=z", "user_id=x&password=%",
                         "user_id=x&password=%1", "user_id=x&password=%GG", "user_id=x&password=y&extra=z"):
                status, headers, _ = request("POST", "/login", body, content_type="application/x-www-form-urlencoded")
                check(status == 400 and "Set-Cookie" not in headers, (body, status, headers))
            status, _, _ = request("POST", "/login?" + urlencode({"user_id": values["user_id"], "password": PASSWORD}), "")
            check(status == 400, "Query-string credentials were accepted")
            status, _, _ = request("POST", "/login?password=URL_SECRET", {"user_id": values["user_id"], "password": PASSWORD})
            check(status == 400, "Query and form fields were merged")
            status, _, _ = request("POST", "/login", urlencode({"user_id": values["user_id"], "password": PASSWORD}), content_type="text/plain")
            check(status == 400, "A non-form body authenticated")
            check(request("POST", "/login", "x" * 16385, content_type="application/x-www-form-urlencoded")[0] == 400,
                  "Oversized form was accepted")
            for path, allowed in (("/login", "POST"), ("/logout", "POST"), ("/session", "GET")):
                status, headers, body = request("PUT", path)
                check(status == 405 and headers.get("Allow") == allowed and "Method not allowed." in body,
                      (path, status, headers, body))
            cookie_a = login(values)
            cookie_b = login(values)
            check(cookie_a != cookie_b and signed_in(cookie_a) and signed_in(cookie_b), "Session recognition/isolation failed")
            for cookie in ("", COOKIE_NAME + "=bad", COOKIE_NAME + "=" + "0" * 64,
                           cookie_a + "; " + cookie_b):
                check(not signed_in(cookie), f"Invalid cookie was accepted: {cookie}")
            # An invalid login must not invalidate an already authenticated session.
            status, _, _ = request("POST", "/login", {"user_id": values["user_id"], "password": "wrong"}, cookie_a)
            check(status == 401 and signed_in(cookie_a), "Failed login damaged an existing session")
            cookie_rotated = login(values, cookie=cookie_a)
            check(not signed_in(cookie_a) and signed_in(cookie_rotated), "Successful login did not rotate the session")
            session_probe(cookie_a, 401)
            session_probe(cookie_rotated, 204)
            check(request("GET", "/logout", cookie=cookie_b)[0] == 405 and signed_in(cookie_b), "GET invalidated a session")
            with ThreadPoolExecutor(max_workers=8) as executor:
                jobs = [executor.submit(signed_in, cookie_rotated) for _ in range(24)]
                executor.submit(sign_out, cookie_rotated).result()
                for job in jobs:
                    job.result()  # A request already in flight may finish before removal.
                check(all(executor.map(lambda _: not signed_in(cookie_rotated), range(12))), "Removed session was accepted")
                check(all(executor.map(lambda _: signed_in(cookie_b), range(12))), "Another session was invalidated")
            sign_out(cookie_rotated)  # Removal is idempotent.
            check(signed_in(cookie_b), "Repeated logout invalidated another session")
            session_probe(cookie_rotated, 401)
            session_probe(cookie_b, 204)
            ping(irc, conn, values["irc_nickname"], "after-session-requests")
            # A malformed stored hash must fail closed through the real sign-in route.
            for bad_hash in ("", "$s1$0e0801$$", "$s1$ff0801$bad$bad"):
                with closing(sqlite3.connect(Path(values["data_path"]) / "User.db")) as db:
                    db.execute("UPDATE User SET passwordHash=?", (bad_hash,))
                    db.commit()
                check(request("POST", "/login", {"user_id": values["user_id"], "password": PASSWORD})[0] == 401,
                      "Malformed stored hash authenticated or crashed the server")
            with closing(sqlite3.connect(Path(values["data_path"]) / "User.db")) as db:
                db.execute("UPDATE User SET passwordHash=?", (original_hash,))
                db.commit()
        output = (directory / "last-output.txt").read_text(encoding="utf-8")
        logs = output + "".join(path.read_text(encoding="utf-8") for path in (directory / "logs").glob("*"))
        check("URL_SECRET" not in logs and PASSWORD not in logs and cookie_b not in logs, "Credentials leaked into logs")
        with web_server(executable, directory, irc, values) as conn:
            check(not signed_in(cookie_b), "A session survived process restart")
            check(signed_in(login(values)), "Persisted account did not authenticate after restart")
            ping(irc, conn, values["irc_nickname"], "after-auth-restart")
    finally:
        irc.close()
    print("PASS: HTTPS forms/encoding, wrong credentials, malformed input and stored hashes, cookie attributes/rotation,")
    print("      concurrent lookup/logout, cross-session isolation, restart invalidation, secret-free logs and IRC PING")


def expiry_case(executable, directory, certificates):
    irc = MappingIrc()
    values = config_text(directory, irc.port, False, "Expiry", "#expiry")
    values.update(web_session_lifetime_sec="4", ssl_certificate_file=str(certificates / "cert.pem"),
                  ssl_private_key_file=str(certificates / "key.pem"))
    write_config(directory / "test.conf", values)
    check(setup(executable, directory, PASSWORD + "\n" + PASSWORD + "\n").returncode == 0, "Setup failed")
    archive = Path(values["data_path"]) / "Archive.db"
    try:
        with web_server(executable, directory, irc, values) as conn:
            first = login(values)
            check(signed_in(first), "New session was unusable")
            for path in PROTECTED_ASSETS:
                check(request(path=path, cookie=first)[0] == 200, (path, "Valid session could not fetch asset"))
            session_probe(first, 204)
            session_probe(None, 401)
            with sender(irc, "Peer") as send:
                send("#expiry", "before session expiry")
                time.sleep(2.5)
                other = login(values)
                eventually(lambda: not signed_in(first), "Session did not expire")
                check(signed_in(other), "Expiry revoked another session")
                session_probe(first, 401)
                session_probe(other, 204)
                check(request(path="/history", cookie=first)[0] == 303, "Expired session could read history")
                for path in PROTECTED_ASSETS:
                    check(request(path=path, cookie=first)[0] == 401 and
                          request(path=path, cookie=other)[0] == 200, (path, "Asset session isolation failed"))
                check(request(path="/live.js", cookie=first)[0] == 200, "Public live client required a session")
                check(request("POST", "/read", {"csrf": "expired", 'conversation': "1", "displayed": "1"}, first)[0] == 401,
                      "Expired session retained mutation access")
                send("#expiry", "after session expiry")
                sign_out(other)
                check(not signed_in(other), "Explicit logout no longer works")
                check(signed_in(login(values)), "Signing in again did not restore access")
                eventually(lambda: len(rows(archive)) == 2, "Session revocation interrupted IRC archiving")
            ping(irc, conn, values["irc_nickname"], "expiry-finished")
    finally:
        irc.close()
    print("PASS: HTTPS expiry removes reads and mutations, isolated sessions, logout/re-sign-in and continuous IRC archive")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-auth-") as temporary:
        directory = Path(temporary)
        executable = args.executable.resolve()
        auth_case(executable, directory, args.openssl)
        expiry = directory / "expiry"
        expiry.mkdir()
        expiry_case(executable, expiry, directory)
        limits = directory / "limits"
        limits.mkdir()
        irc = MappingIrc()
        try:
            values = config_text(limits, irc.port, False, "Limits", "#limits")
            values.update(user_id="\uad6c" * 85 + "x", ssl_certificate_file=str(directory / "cert.pem"),
                          ssl_private_key_file=str(directory / "key.pem"))
            password = "\uad6c" * 1365 + "x"
            write_config(limits / "test.conf", values)
            check(setup(executable, limits, password + "\n" + password + "\n").returncode == 0, "Maximum-size setup failed")
            with web_server(executable, limits, irc, values):
                check(signed_in(login(values, password)), "Maximum-size UTF-8 setup could not sign in")
        finally:
            irc.close()
        print("PASS: maximum-size UTF-8 user ID and password round-trip through setup and encoded form")


if __name__ == "__main__":
    main()
