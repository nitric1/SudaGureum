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
        self.closed = []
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
            with self.changed:
                self.closed.append(conn)
                self.changed.notify_all()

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


def signal_child(pid, ctrl_break=False):
    if os.name == "nt":
        # A helper attaches only to the child's hidden dedicated console.
        # It never broadcasts a control event to the invoking terminal.
        subprocess.run([sys.executable, __file__, "--signal-child", str(pid),
                        "break" if ctrl_break else "interrupt"], check=True)
    else:
        os.kill(pid, signal.SIGTERM)


def launch(executable, config, directory):
    kwargs = {}
    if os.name == "nt":
        startup = subprocess.STARTUPINFO()
        startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
        startup.wShowWindow = 0
        kwargs.update(creationflags=subprocess.CREATE_NEW_CONSOLE, startupinfo=startup)
    return subprocess.Popen(
        [str(executable), "--config", str(config)], cwd=directory,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kwargs)


def certificate(directory, openssl, names="DNS:localhost,IP:127.0.0.1"):
    subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                    "-keyout", str(directory / "key.pem"), "-out", str(directory / "cert.pem"),
                    "-days", "1", "-subj", "/CN=localhost", "-addext", f"subjectAltName={names}"],
                   check=True, capture_output=True)


def config_text(directory, port, tls, nickname, channel):
    values = dict(user_id="test owner", irc_server_name="test network", irc_host="127.0.0.1",
                irc_port=str(port), irc_tls=str(tls).lower(), irc_nickname=nickname,
                irc_channel=channel, ssl_certificate_file=str(directory / "cert.pem"),
                ssl_private_key_file=str(directory / "key.pem"), data_path=str(directory / "data"),
                log_path=str(directory / "logs"), irc_client_close_timeout_sec="1",
                web_path=str(Path(__file__).resolve().parents[1] / "Web"))
    if tls:
        values["irc_ca_file"] = str(directory / "cert.pem")
    return values


def write_config(path, values):
    path.write_text("".join(f"{key}={value}\n" for key, value in values.items()), encoding="utf-8")


def assert_https():
    with socket.create_connection(("127.0.0.1", 44444), timeout=3) as raw:
        with ssl._create_unverified_context().wrap_socket(raw, server_hostname="localhost") as conn:
            conn.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")
            response = b""
            while b"</html>" not in response:
                data = conn.recv(4096)
                check(data, f"Incomplete HTTPS response: {response}")
                response += data
            check(b"200 OK" in response, repr(response))
            check(b"Sign in" in response and b"no-store" in response, repr(response))


def connection_case(executable, directory, irc, config, nickname, channel):
    with irc.changed:
        irc.frames.clear()
    connection_index = len(irc.connections)
    process = launch(executable, config, directory)
    held_http = None
    try:
        irc.wait(nickname, f"NICK :{nickname}")
        irc.wait(nickname, f"JOIN :{channel}")
        conn = irc.connections[connection_index]
        # EOF must leave the client connected after the old console loop would end.
        time.sleep(1.2)
        irc.send(conn, b"PING :stage1-probe\r\n")
        irc.wait(nickname, "PONG :stage1-probe")
        check(process.poll() is None, "Client exited while its input was closed")
        assert_https()
        held_http = ssl._create_unverified_context().wrap_socket(
            socket.create_connection(("127.0.0.1", 44444), timeout=3), server_hostname="localhost")

        # A separate IRC client sends through the server's normal receive path.
        with socket.create_connection(("127.0.0.1", irc.port), timeout=3) as raw:
            sender = raw
            if irc.context:
                sender = ssl._create_unverified_context().wrap_socket(raw, server_hostname="localhost")
            with sender:
                sender.sendall(f"USER sender 0 * :sender\r\nNICK sender\r\nJOIN {channel}\r\nPRIVMSG {channel} :stage1 incoming\r\n".encode())
                irc.wait("sender", f"PRIVMSG {channel} :stage1 incoming")

        started_shutdown = time.monotonic()
        signal_child(process.pid, ctrl_break=irc.ignore_quit)
        irc.wait(nickname, "QUIT :Bye!")
        output = process.communicate(timeout=8)[0].decode(errors="replace")
        check(process.returncode == 0, output)
        check(time.monotonic() - started_shutdown < 5, "Shutdown exceeded the configured close timeout plus test allowance")
        check("stage1 incoming" in output, output)
        check(held_http.recv(1) == b"", "Active HTTPS connection survived shutdown")
        with irc.changed:
            check(irc.changed.wait_for(lambda: conn in irc.closed, timeout=2), "IRC transport survived shutdown")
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
        if held_http:
            held_http.close()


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
    cases += [(dict(base, irc_connect_timeout_sec=value), "irc_connect_timeout_sec") for value in ("0", "-1", "1x")]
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


def pending_tls_case(executable, directory):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(5)
        config = directory / "pending.conf"
        write_config(config, config_text(directory, listener.getsockname()[1], True, "Pending", "#pending"))
        process = launch(executable, config, directory)
        try:
            # Accept TCP but never answer the client's TLS handshake.
            with listener.accept()[0] as conn:
                conn.settimeout(3)
                assert_https()
                signal_child(process.pid)
                output = process.communicate(timeout=5)[0].decode(errors="replace")
                check(process.returncode == 0, output)
                check(">>> USER" not in output and ">>> QUIT" not in output,
                      "IRC commands were sent before the TLS handshake completed")
                while conn.recv(4096):
                    pass
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate()
    print("PASS: shutdown during a stalled TLS handshake")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    executable = args.executable.resolve()
    # A live listener belongs to someone else; never terminate or reuse it.
    with socket.socket() as probe:
        probe.settimeout(1)
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-stage1-") as temp:
        directory = Path(temp)
        certificate(directory, args.openssl)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(directory / "cert.pem", directory / "key.pem")
        invalid_cases(executable, directory)
        for tls, nickname, channel in ((False, "StageOne", "#plain-test"),
                                       (True, "\uc218\ub2e4\uad6c\ub984", "#tls-test")):
            irc = LocalIrc(context if tls else None)
            config = directory / "test.conf"
            values = config_text(directory, irc.port, tls, nickname, channel)
            values['data_path'] = str(directory / ('tls-data' if tls else 'plain-data'))
            write_config(config, values)
            original_config = config.read_bytes()
            try:
                for _ in range(2):
                    connection_case(executable, directory, irc, config, nickname, channel)
                    check(config.read_bytes() == original_config, "Restart configuration changed")
            finally:
                irc.close()
            print(f"PASS: {'TLS' if tls else 'plain'} configured JOIN, EOF/PING, HTTPS, shutdown, unchanged-config restart")
        irc = LocalIrc(context, ignore_quit=True)
        values = config_text(directory, irc.port, True, "SlowPeer", "#slow-peer")
        values['data_path'] = str(directory / 'slow-peer-data')
        write_config(config, values)
        try:
            connection_case(executable, directory, irc, config, "SlowPeer", "#slow-peer")
        finally:
            irc.close()
        print("PASS: bounded shutdown with an unresponsive TLS peer (Ctrl+Break on Windows)")
        pending_tls_case(executable, directory)


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "--signal-child":
        kernel = ctypes.windll.kernel32
        kernel.FreeConsole()
        check(kernel.AttachConsole(int(sys.argv[2])), "Cannot attach the isolated child console")
        handler_type = ctypes.WINFUNCTYPE(ctypes.c_int, ctypes.c_uint)
        ignore_signal = handler_type(lambda _event: 1)
        check(kernel.SetConsoleCtrlHandler(ignore_signal, True), "Cannot protect the signal helper")
        check(kernel.GenerateConsoleCtrlEvent(1 if sys.argv[3] == "break" else 0, 0),
              "Cannot signal the isolated child console")
        # Give the console subsystem time to deliver the event before detaching.
        time.sleep(0.1)
        kernel.FreeConsole()
    else:
        main()
