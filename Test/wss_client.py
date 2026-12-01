"""Independent HTTPS/WSS client for the public conversation API (Python standard library)."""

import argparse
import base64
import getpass
import hashlib
import http.client
import json
import os
import socket
import ssl
import struct
from pathlib import Path
from urllib.parse import urlencode, urlsplit


def channel_conversations(server):
    """Select channel-only fixture targets from the typed public catalog."""
    return [row for row in server["conversations"] if row["kind"] == "channel"]


def conversation_scope(channel_scope):
    """Build a shared open selector from a fixture's channel control binding."""
    return {"conversation" if key == "channel" else key: value for key, value in channel_scope.items()}


class UpgradeRejected(Exception):
    def __init__(self, status):
        super().__init__(f"WebSocket upgrade rejected: HTTP {status}")
        self.status = status


class Client:
    def __init__(self, base_url, cookie, context=None, origin=None, path="/ws", prior_http_request=False):
        url = urlsplit(base_url)
        if url.scheme != "https" or not url.hostname:
            raise ValueError("Use an HTTPS base URL")
        self.context = context or ssl.create_default_context()
        self.socket = self.context.wrap_socket(socket.create_connection((url.hostname, url.port or 443), timeout=8),
                                               server_hostname=url.hostname)
        self.stream = self.socket.makefile("rb")
        self.results = {}
        self.events = []
        self.command_serial = 0
        self.closed = False
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        headers = [f"GET {path} HTTP/1.1", f"Host: {url.netloc}", "Connection: Upgrade", "Upgrade: websocket",
                   "Sec-WebSocket-Version: 13", f"Sec-WebSocket-Key: {key}"]
        if cookie is not None:
            headers.append(f"Cookie: {cookie}")
        if origin is not False:
            headers.append(f"Origin: {origin or 'https://' + url.netloc}")
        preface = f"GET /login HTTP/1.1\r\nHost: {url.netloc}\r\n\r\n" if prior_http_request else ""
        self.socket.sendall((preface + "\r\n".join(headers) + "\r\n\r\n").encode("ascii"))
        try:
            if prior_http_request:
                if int(self.stream.readline().split()[1]) != 200:
                    raise ValueError("Prior HTTPS request failed")
                length = 0
                while True:
                    line = self.stream.readline()
                    if line == b"\r\n":
                        break
                    if not line:
                        raise EOFError("Prior HTTPS response ended early")
                    if line.lower().startswith(b"content-length:"):
                        length = int(line.split(b":", 1)[1])
                self._read(length)
            status = int(self.stream.readline().split()[1])
            response = {}
            while True:
                line = self.stream.readline()
                if not line:
                    raise EOFError("Connection ended during the upgrade")
                if line == b"\r\n":
                    break
                name, value = line.decode("ascii").split(":", 1)
                response[name.lower()] = value.strip()
            if status != 101:
                raise UpgradeRejected(status)
            expected = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            if response.get("sec-websocket-accept") != expected or response.get("upgrade", "").lower() != "websocket":
                raise ValueError("Invalid WebSocket upgrade response")
        except BaseException:
            self.dispose()
            raise

    def frame(self, opcode, payload=b"", final=True):
        mask = os.urandom(4)
        header = bytes([(128 if final else 0) | opcode])
        size = len(payload)
        header += bytes([128 | size]) if size < 126 else bytes([128 | 126]) + struct.pack("!H", size) if size <= 65535 else bytes([128 | 127]) + struct.pack("!Q", size)
        self.socket.sendall(header + mask + bytes(byte ^ mask[index % 4] for index, byte in enumerate(payload)))

    def _read(self, count):
        data = self.stream.read(count)
        if len(data) != count:
            raise EOFError("WebSocket connection closed")
        return data

    def receive_frame(self):
        first, second = self._read(2)
        if first & 112 or second & 128:
            raise ValueError("Invalid server frame")
        size = second & 127
        if size == 126:
            size = struct.unpack("!H", self._read(2))[0]
        elif size == 127:
            size = struct.unpack("!Q", self._read(8))[0]
        return first & 15, bool(first & 128), self._read(size)

    def receive(self):
        parts = []
        while True:
            opcode, final, payload = self.receive_frame()
            if opcode == 8:
                self.closed = True
                self.frame(8, payload)
                raise EOFError("WebSocket close received")
            if opcode == 9:
                self.frame(10, payload)
                continue
            if opcode == 10:
                continue
            if opcode not in (0, 1):
                raise ValueError("Expected a text message")
            parts.append(payload)
            if final:
                return json.loads(b"".join(parts).decode("utf-8"))

    def send_request(self, ident, operation="catalog.list", fragmented=False, params=None):
        request = dict(type="request", id=ident, op=operation)
        if params is not None:
            request["params"] = params
        data = json.dumps(request, ensure_ascii=False).encode("utf-8")
        if fragmented:
            middle = len(data) // 2
            self.frame(1, data[:middle], final=False)
            self.frame(9, b"between fragments")
            self.frame(0, data[middle:])
        else:
            self.frame(1, data)

    def result(self, ident):
        while ident not in self.results:
            message = self.receive()
            if message.get("type") == "event":
                self.events.append(message)
            elif message.get("type") in ("result", "error"):
                self.results[message.get("id")] = message
            else:
                raise ValueError("Unknown response envelope")
        return self.results.pop(ident)

    def command(self, operation, **params):
        """Issue once and correlate the reply. A failed transport never replays a mutation."""
        self.command_serial += 1
        ident = f"command-{self.command_serial}"
        self.send_request(ident, operation, params=params or None)
        return self.result(ident)

    def send_submission(self, server, conversation, identifier, text):
        return self.command("submission.send", server=server, conversation=conversation, id=identifier, text=text)

    def get_submission(self, server, conversation, identifier):
        return self.command("submission.get", server=server, conversation=conversation, id=identifier)

    def acknowledge_read(self, server, conversation, displayed):
        return self.command("conversation.read", server=server, conversation=conversation, displayed=displayed)

    def close(self):
        if self.closed:
            self.dispose()
            return
        try:
            self.frame(8, struct.pack("!H", 1000))
            while True:
                opcode, _, payload = self.receive_frame()
                if opcode == 8:
                    if payload and payload[:2] != struct.pack("!H", 1000):
                        raise ValueError("Missing normal close response")
                    break
                if opcode == 9:
                    self.frame(10, payload)
        finally:
            self.closed = True
            self.dispose()

    def dispose(self):
        self.stream.close()
        self.socket.close()


def sign_in(base_url, user_id, password, context):
    url = urlsplit(base_url)
    if url.scheme != "https":
        raise ValueError("Sign-in requires HTTPS")
    connection = http.client.HTTPSConnection(url.hostname, url.port or 443, context=context, timeout=8)
    try:
        connection.request("POST", "/login", urlencode(dict(user_id=user_id, password=password)),
                           {"Content-Type": "application/x-www-form-urlencoded", "Connection": "close"})
        response = connection.getresponse()
        response.read()
        cookie = response.getheader("Set-Cookie", "")
        if response.status != 303 or not cookie.startswith("__Host-SudaGureumSession="):
            raise ValueError("Sign-in failed")
        return cookie.split(";", 1)[0]
    finally:
        connection.close()


class Account:
    """Replace a complete account snapshot, ignoring superseded deliveries."""

    def __init__(self, generation):
        self.generation = generation
        self.epoch, self.revision, self.state = None, 0, None
        self.unread_revision = -1

    def apply(self, data):
        if data["generation"] != self.generation:
            return False
        if self.epoch == data["epoch"] and int(data["revision"]) <= self.revision:
            return False
        state = dict(data["state"])
        unread_revision = int(state["unread"]["revision"])
        if self.epoch == data["epoch"] and unread_revision < self.unread_revision:
            # A read result can arrive before an older account frame.
            state["unread"], state["mentions"] = self.state["unread"], self.state["mentions"]
        else:
            self.unread_revision = unread_revision
        self.epoch, self.revision = data["epoch"], int(data["revision"])
        self.state = state
        return True

    def acknowledge(self, result, epoch):
        """Apply a WSS or HTTPS read result before later account frames in its dispatch epoch."""
        revision = int(result["unread_revision"])
        if self.state is None or epoch != self.epoch or result.get("epoch", epoch) != epoch or revision < self.unread_revision:
            return False
        self.unread_revision = revision
        self.state["unread"] = dict(self.state["unread"], revision=str(revision), conversations=[
            dict(row, read_position=result["read_position"], count=result["unread"])
            if row["conversation"] == result["conversation"] else row for row in self.state["unread"]["conversations"]])
        self.state["mentions"] = dict(self.state["mentions"], revision=str(revision), entries=[
            row for row in self.state["mentions"]["entries"]
            if row["conversation"] != result["conversation"] or int(row["message"]) > int(result["read_position"])])
        return True


class Conversation:
    """Apply whole batches by stable identity before exposing their saved position."""

    def __init__(self, generation):
        self.generation = generation
        self.entries, self.submissions, self.gaps = {}, {}, {}
        self.position = None
        self.state = None
        self.identity = None

    def apply(self, data):
        if data["generation"] != self.generation:
            return False
        identity = (data["server"], data["conversation"], data["kind"])
        position = data["position"]
        if data["kind"] not in ("channel", "peer") or self.identity is not None and identity != self.identity:
            return False
        if (position["server"], position["conversation"]) != identity[:2] or data["kind"] == "peer" and position["gap"] != "0":
            return False
        self.identity = identity
        if data["history"] == "recent" and data["mode"] in ("snapshot", "fresh_state"):
            self.entries.clear()
            self.submissions.clear()
            self.gaps.clear()
        elif data["reset"] == "durable_position_unavailable":
            self.submissions.clear()
            self.gaps.clear()
        self.entries.update((entry["id"], entry) for entry in data["entries"])
        self.submissions.update((entry["id"], entry) for entry in data["state"]["submissions"]["changes"])
        if data["kind"] == "channel":
            self.gaps.update((entry["id"], entry) for entry in data["state"]["collection"]["gaps"])
        self.state = data["state"]
        self.position = dict(data["position"])
        return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base_url", help="For example https://localhost:44444")
    parser.add_argument("--user-id", required=True)
    parser.add_argument("--ca-file")
    parser.add_argument("--server", help="Stable catalog server key for a conversation")
    parser.add_argument("--conversation", help="Typed catalog conversation ID; requires --server")
    parser.add_argument("--position-file", type=Path, help="Resume/save a conversation position between runs")
    parser.add_argument("--account", action="store_true", help="Follow public account state on the same socket")
    parser.add_argument("--mentions-before", help="Follow mentions older than this message ID; requires --account")
    parser.add_argument("--send", help="Send this single line once; requires --server, --conversation and --submission-id")
    parser.add_argument("--submission-id", help="Saved 32-character lowercase hex attempt ID; use again only for lookup")
    parser.add_argument("--read", action="store_true", help="Acknowledge each displayed complete live-end batch (requires --conversation)")
    parser.add_argument("--lookup", action="store_true", help="Look up --submission-id without sending")
    args = parser.parse_args()
    if (args.send is not None or args.lookup) and not (args.server and args.conversation and args.submission_id):
        parser.error("--send/--lookup require --server, --conversation and --submission-id")
    if args.read and not args.conversation:
        parser.error("--read requires --server and --conversation")
    if args.send is not None and args.lookup:
        parser.error("Choose either --send or --lookup")
    context = ssl.create_default_context(cafile=args.ca_file)
    cookie = sign_in(args.base_url, args.user_id, getpass.getpass("Password: "), context)
    client = Client(args.base_url, cookie, context)
    try:
        client.send_request("first")
        client.send_request("second")
        client.send_request("unsupported", "example.unknown")
        for ident in ("second", "first", "unsupported"):
            print(json.dumps(client.result(ident), ensure_ascii=False))
        account = Account("account")
        if args.mentions_before and not args.account:
            parser.error("--mentions-before requires --account")
        if args.account:
            params = dict(generation=account.generation)
            if args.mentions_before:
                params["mentions_before"] = args.mentions_before
            client.send_request("account", "account.open", params=params)
            result = client.result("account")
            if result["type"] == "result":
                account.apply(result["data"])
            print(json.dumps(result, ensure_ascii=False), flush=True)
        if args.conversation:
            if not args.server:
                parser.error("--conversation requires --server")
            params = dict(server=args.server, conversation=args.conversation, generation="1")
            if args.position_file and args.position_file.exists():
                params["position"] = json.loads(args.position_file.read_text(encoding="utf-8"))
            conversation = Conversation("1")
            def applied(message):
                print(json.dumps(message, ensure_ascii=False), flush=True)
                if message.get("event") == "account.batch":
                    account.apply(message["data"])
                    return
                if message["type"] != "error" and conversation.apply(message["data"]) and args.position_file:
                    temporary = args.position_file.with_name(args.position_file.name + ".tmp")
                    temporary.write_text(json.dumps(conversation.position) + "\n", encoding="utf-8")
                    temporary.replace(args.position_file)
            client.send_request("open", "conversation.open", params=params)
            result = client.result("open")
            applied(result)
            if result["type"] == "error":
                return
            if args.send is not None or args.lookup:
                outcome = client.send_submission(args.server, args.conversation, args.submission_id, args.send) if args.send is not None else \
                    client.get_submission(args.server, args.conversation, args.submission_id)
                print(json.dumps(outcome, ensure_ascii=False), flush=True)
            # --read is explicit: this CLI displays and follows the live end, unlike a background reader.
            def acknowledge():
                if args.read and conversation.position and conversation.position["message"] != "0":
                    dispatched_epoch = account.epoch
                    reply = client.acknowledge_read(args.server, args.conversation, conversation.position["message"])
                    print(json.dumps(reply, ensure_ascii=False), flush=True)
                    if reply["type"] == "result":
                        account.acknowledge(reply["data"], dispatched_epoch)
            if not result["data"]["more"]:
                acknowledge()
            client.socket.settimeout(None)
            try:
                while True:
                    message = client.events.pop(0) if client.events else client.receive()
                    applied(message)
                    if message.get("event") == "conversation.batch" and not message["data"]["more"]:
                        acknowledge()
            except KeyboardInterrupt:
                pass
        elif args.account:
            client.socket.settimeout(None)
            try:
                while True:
                    message = client.events.pop(0) if client.events else client.receive()
                    if message.get("event") == "account.batch":
                        account.apply(message["data"])
                    print(json.dumps(message, ensure_ascii=False), flush=True)
            except KeyboardInterrupt:
                pass
    finally:
        client.close()


if __name__ == "__main__":
    main()
