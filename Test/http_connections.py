"""Exercise persistent HTTPS, TLS closure and incomplete requests on loopback."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import socket
import ssl
import tempfile
import time

from stage1_integration import check, config_text
from stage2_integration import MappingIrc, ping
from stage3_auth import certificate, web_server


def connect():
    context = ssl._create_unverified_context()
    raw = socket.create_connection(("127.0.0.1", 44444), timeout=5)
    return context.wrap_socket(raw, server_hostname="localhost")


def read_response(stream):
    status = stream.readline()
    check(status.startswith(b"HTTP/1.1 200 "), f"Unexpected status: {status!r}")
    headers = {}
    while True:
        line = stream.readline()
        check(line, "Connection closed in response headers")
        if line == b"\r\n":
            break
        key, value = line.split(b":", 1)
        headers[key.strip().lower()] = value.strip()
    body = stream.read(int(headers[b"content-length"]))
    check(b"<h2>Sign in</h2>" in body, "Incomplete sign-in response")


def persistent_client():
    with connect() as connection:
        with connection.makefile("rb") as stream:
            # Queue the next request while the previous response is being written.
            request = b"GET /login HTTP/1.1\r\nHost: localhost\r\n\r\n"
            connection.sendall(request * 10)
            for _ in range(10):
                read_response(stream)
        connection.unwrap().close()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-http-") as temporary:
        directory = Path(temporary)
        certificate(directory, "openssl")
        values = config_text(directory, 0, False, "HttpTest", "#http")
        values["http_server_keep_alive_timeout_sec"] = "1"
        irc = MappingIrc()
        values["irc_port"] = str(irc.port)
        try:
            with web_server(args.executable.resolve(), directory, irc, values) as irc_connection:
                with connect() as connection:
                    connection.unwrap().close()
                with ThreadPoolExecutor(max_workers=8) as workers:
                    list(workers.map(lambda _: persistent_client(), range(32)))
                with connect() as connection:
                    with connection.makefile("rb") as stream:
                        connection.sendall(b"GET /login HTTP/1.1\r\nHost: localhost\r\n\r\n")
                        read_response(stream)
                        time.sleep(1.3)
                        check(stream.read(1) == b"", "Idle connection was not closed")
                # A browser may close the TCP connection without a TLS close_notify.
                with connect() as connection:
                    with connection.makefile("rb") as stream:
                        connection.sendall(b"GET /login HTTP/1.1\r\nHost: localhost\r\n\r\n")
                        read_response(stream)
                    raw = socket.socket(fileno=connection.detach())
                    raw.settimeout(5)
                    raw.shutdown(socket.SHUT_WR)
                    while raw.recv(4096):
                        pass
                    raw.close()
                ping(irc, irc_connection, values["irc_nickname"], "http-finished")
            output = (directory / "last-output.txt").read_text(encoding="utf-8")
            warnings = [line for line in output.splitlines() if "[warning]" in line or "[error]" in line]
            check(not warnings, "\n".join(warnings[:12]))
            print("PASS: orderly TLS close, persistent/pipelined HTTPS across workers, idle timeout and browser TCP close")
            with web_server(args.executable.resolve(), directory, irc, values):
                with connect() as connection:
                    connection.sendall(b"POST /login HTTP/1.1\r\nHost: localhost\r\nContent-Length: 50\r\n\r\nshort")
                    connection.unwrap().close()
            output = (directory / "last-output.txt").read_text(encoding="utf-8")
            check("[warning]" in output and "incomplete HTTP request" in output,
                  "A truncated request was not reported")
            print("PASS: TLS closure during an incomplete request remains a warning")
        finally:
            irc.close()


if __name__ == "__main__":
    main()
