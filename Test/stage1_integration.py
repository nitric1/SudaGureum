"""Run against a built executable using only loopback IRC and temporary files."""

import argparse
import contextlib
import ctypes
import os
from pathlib import Path
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time


def check(condition, message):
    if not condition:
        raise AssertionError(message)


class LocalIrc:
    def __init__(self, tls_context=None, ignore_quit=False):
        self.context = tls_context
        self.ignore_quit = ignore_quit
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen()
        self.port = self.listener.getsockname()[1]
        self.frames = []
        self.connections = []
        self.changed = threading.Condition()
        self.sending = threading.Lock()
        threading.Thread(target=self.accept, daemon=True).start()

    def send(self, conn, data):
        with self.sending:
            conn.sendall(data)

    def accept(self):
        while True:
            try:
                conn, _ = self.listener.accept()
                if self.context:
                    conn = self.context.wrap_socket(conn, server_side=True)
                self.connections.append(conn)
                threading.Thread(target=self.read, args=(conn,), daemon=True).start()
            except (OSError, ssl.SSLError):
                return

    def read(self, conn):
        nickname = None
        user_seen = False
        registered = False
        try:
            with conn.makefile("rb") as stream:
                for raw in stream:
                    line = raw.decode("utf-8").rstrip("\r\n")
                    command, _, value = line.partition(" ")
                    if command == "NICK":
                        nickname = value.lstrip(":")
                    elif command == "USER":
                        user_seen = True
                    with self.changed:
                        self.frames.append((nickname, line))
                        self.changed.notify_all()
                    if nickname and user_seen and not registered:
                        registered = True
                        self.send(conn, f":local 001 {nickname} :Welcome\r\n".encode())
                    if command == "JOIN":
                        self.send(conn, f":{nickname}!test@localhost JOIN {value}\r\n".encode())
                    elif command == "PRIVMSG":
                        for other in self.connections:
                            if other is not conn:
                                with contextlib.suppress(OSError):
                                    self.send(other, f":{nickname}!test@localhost {line}\r\n".encode())
                    elif command == "QUIT" and not self.ignore_quit:
                        self.send(conn, b"ERROR :Closing link\r\n")
                        break
        except (OSError, UnicodeError):
            pass
        finally:
            conn.close()

    def wait(self, nickname, command, timeout=8):
        deadline = time.monotonic() + timeout
        with self.changed:
            while not any(nick == nickname and line == command for nick, line in self.frames):
                remaining = deadline - time.monotonic()
                check(remaining > 0, f"IRC did not receive {nickname!r}: {command!r}; got {self.frames}")
                self.changed.wait(remaining)

    def close(self):
        self.listener.close()
        for conn in self.connections:
            with contextlib.suppress(OSError):
                conn.shutdown(socket.SHUT_RDWR)
                conn.close()


def signal_child(pid):
    if os.name == "nt":
        # A helper attaches only to the child's hidden dedicated console.
        # It never broadcasts a control event to the invoking terminal.
        subprocess.run([sys.executable, __file__, "--signal-child", str(pid)], check=True)
    else:
        os.kill(pid, signal.SIGTERM)


def launch(executable, config, directory, console):
    kwargs = {}
    if os.name == "nt":
        startup = subprocess.STARTUPINFO()
        startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        startup.wShowWindow = 0
        kwargs.update(creationflags=subprocess.CREATE_NEW_CONSOLE, startupinfo=startup)
    return subprocess.Popen(
        [str(executable), "--config", str(config)], cwd=directory,
        stdin=subprocess.PIPE if console else subprocess.DEVNULL,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kwargs)


def config_text(directory, port, tls, nickname, channel):
    return dict(user_id="test owner", irc_server_name="test network", irc_host="127.0.0.1",
                irc_port=str(port), irc_tls=str(tls).lower(), irc_nickname=nickname,
                irc_channel=channel, ssl_certificate_file=str(directory / "cert.pem"),
                ssl_private_key_file=str(directory / "key.pem"), data_path=str(directory / "data"),
                log_path=str(directory / "logs"), irc_client_close_timeout_sec="1")


def write_config(path, values):
    path.write_text("".join(f"{key}={value}\n" for key, value in values.items()), encoding="utf-8")


def assert_https():
    with socket.create_connection(("127.0.0.1", 44444), timeout=3) as raw:
        with ssl._create_unverified_context().wrap_socket(raw, server_hostname="localhost") as conn:
            conn.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
            response = b""
            while b"Index page" not in response:
                data = conn.recv(4096)
                check(data, f"Incomplete HTTPS response: {response}")
                response += data
            check(b"200 OK" in response, repr(response))


def connection_case(executable, directory, tls_context, tls, nickname, channel, console, ignore_quit=False):
    irc = LocalIrc(tls_context if tls else None, ignore_quit)
    config = directory / "test.conf"
    write_config(config, config_text(directory, irc.port, tls, nickname, channel))
    process = launch(executable, config, directory, console)
    try:
        irc.wait(nickname, f"NICK :{nickname}")
        irc.wait(nickname, f"JOIN :{channel}")
        conn = irc.connections[0]
        irc.send(conn, b"PING :stage1-probe\r\n")
        irc.wait(nickname, "PONG :stage1-probe")
        check(process.poll() is None, "Client exited while its input was closed")
        assert_https()

        # A separate IRC client sends through the server's normal receive path.
        with socket.create_connection(("127.0.0.1", irc.port), timeout=3) as raw:
            sender = raw
            if tls:
                sender = ssl._create_unverified_context().wrap_socket(raw, server_hostname="localhost")
            with sender:
                sender.sendall(f"USER sender 0 * :sender\r\nNICK sender\r\nJOIN {channel}\r\nPRIVMSG {channel} :stage1 incoming\r\n".encode())
                irc.wait("sender", f"PRIVMSG {channel} :stage1 incoming")

        if console:
            process.stdin.write(b"stage1 outgoing\n")
            process.stdin.flush()
            irc.wait(nickname, f"PRIVMSG {channel} :stage1 outgoing")
            process.stdin.write(b"\n")
            process.stdin.flush()
        signal_child(process.pid)
        irc.wait(nickname, "QUIT :Bye!")
        output = process.communicate(timeout=8)[0].decode(errors="replace")
        check(process.returncode == 0, output)
        check("stage1 incoming" in output, output)
        with socket.socket() as probe:
            probe.settimeout(1)
            check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "HTTPS is still listening after shutdown")
    finally:
        if process.poll() is None:
            process.kill()
        if process.stdout and not process.stdout.closed:
            output = process.communicate()[0]
            if output:
                print(output.decode(errors="replace"))
        irc.close()


def invalid_cases(executable, directory):
    base = config_text(directory, 12345, False, "TestNick", "#test")
    path = directory / "invalid.conf"
    cases = []
    for key in ("user_id", "irc_server_name", "irc_host", "irc_port", "irc_tls", "irc_nickname", "irc_channel"):
        values = dict(base)
        del values[key]
        cases.append((values, key))
        cases.append((dict(base, **{key: ""}), key))
    for value in ("0", "65536", "-1", "+6667", "12x", "999999999999999999999999"):
        cases.append((dict(base, irc_port=value), "irc_port"))
    cases += [(dict(base, irc_tls="maybe"), "irc_tls"),
              (dict(base, irc_nickname="bad nick"), "irc_nickname"),
              (dict(base, irc_nickname="bad,nick"), "irc_nickname"),
              (dict(base, irc_channel="no-prefix"), "irc_channel"),
              (dict(base, irc_channel="#a,#b"), "irc_channel")]
    for values, expected in cases:
        write_config(path, values)
        result = subprocess.run([str(executable), "--config", str(path)], cwd=directory,
                                capture_output=True, timeout=5)
        check(result.returncode != 0 and expected.encode() in result.stdout + result.stderr,
              f"Expected error naming {expected}: {result}")
    for args in ([], ["--config", str(directory / "absent.conf")]):
        result = subprocess.run([str(executable), *args], cwd=directory, capture_output=True, timeout=5)
        check(result.returncode != 0 and b"config" in result.stdout + result.stderr, repr(result))
    print(f"PASS: {len(cases) + 2} invalid/missing configuration cases")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--console", action="store_true", help="Test the stage 1.1 console sender")
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    executable = args.executable.resolve()
    # A live listener belongs to someone else; never terminate or reuse it.
    with socket.socket() as probe:
        probe.settimeout(1)
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-stage1-") as temp:
        directory = Path(temp)
        subprocess.run([args.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", str(directory / "key.pem"), "-out", str(directory / "cert.pem"),
                        "-days", "1", "-subj", "/CN=localhost"], check=True, capture_output=True)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(directory / "cert.pem", directory / "key.pem")
        invalid_cases(executable, directory)
        for tls, nickname, channel in ((False, "StageOne", "#plain-test"),
                                       (True, "\uc218\ub2e4\uad6c\ub984", "#tls-test")):
            for _ in range(2):
                connection_case(executable, directory, context, tls, nickname, channel, args.console)
            print(f"PASS: {'TLS' if tls else 'plain'} registration, configured target, PING, HTTPS, shutdown, restart")
        if not args.console:
            connection_case(executable, directory, context, True, "SlowPeer", "#slow-peer", False, True)
            print("PASS: shutdown with an unresponsive TLS peer")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--signal-child":
        kernel = ctypes.windll.kernel32
        kernel.FreeConsole()
        check(kernel.AttachConsole(int(sys.argv[2])), "Cannot attach the isolated child console")
        kernel.SetConsoleCtrlHandler(None, True)
        check(kernel.GenerateConsoleCtrlEvent(0, 0), "Cannot signal the isolated child console")
        # Give the console subsystem time to deliver the event before detaching.
        time.sleep(0.1)
        kernel.FreeConsole()
    else:
        main()
