"""Exercise typed composer commands through local IRC, authenticated WSS and Chrome."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import uuid

from channel_join import membership
from keyed_join import check_logs
from stage1_integration import check, certificate
from stage1_send import SendingIrc, Peer, csrf, submit, completed
from stage2_integration import eventually, ping, rows
from stage3_auth import login, request, web_server
from multiple_servers import add_profile
from server_connections import checked_control
from stage3_history import prepare
from stage3_setup import PASSWORD
from submission_wss import BASE, CONTEXT, catalog, settled
from wss_client import channel_conversations, Client


class CommandIrc(SendingIrc):
    def __init__(self, labels=False):
        self.labels = labels
        self.held = []
        self.control_frames = []
        self.away = {}
        self.silent_away = set()
        self.message_labels = {}
        self.held_joins = set()
        self.held_parts = set()
        super().__init__(echo=True)

    def confirm(self, conn, channel):
        super().confirm(conn, channel)
        nick = self.names[conn]
        self.send(conn, (f":local 353 {nick} = {channel} :{nick} Alpha Peer\r\n"
                         f":local 366 {nick} {channel} :End\r\n").encode())

    def rename_reply(self, conn, target, label=""):
        old = self.names[conn]
        self.names[conn] = target
        tag = f"@label={label} " if label else ""
        for other in list(self.connections):
            if other not in self.closed:
                self.send(other, f"{tag if other is conn else ''}:{old}!test@localhost NICK :{target}\r\n".encode())

    def read(self, conn):
        registered = user_seen = False
        try:
            with conn.makefile("rb") as stream:
                for raw in stream:
                    line = raw.decode().rstrip("\r\n")
                    label = ""
                    if line.startswith("@"):
                        tags, _, line = line.partition(" ")
                        label = dict(item.partition("=")[::2] for item in tags[1:].split(";")).get("label", "")
                    command, _, value = line.partition(" ")
                    nick = self.names.get(conn)
                    if command == "NICK" and not registered:
                        self.names[conn] = nick = value.lstrip(":")
                    if command == "USER":
                        user_seen = True
                    with self.changed:
                        self.frames.append((nick, line))
                        self.changed.notify_all()
                    tag = f"@label={label} " if label else ""
                    if command == "CAP" and value == "LS :302":
                        caps = "batch labeled-response" if self.labels else ""
                        self.send(conn, f":local CAP * LS :{caps}\r\n".encode())
                    elif command == "CAP" and value.startswith("REQ "):
                        self.send(conn, f":local CAP * ACK :{value[4:].lstrip(':')}\r\n".encode())
                    if nick and user_seen and not registered:
                        registered = True
                        self.send(conn, f":local 001 {nick} :Welcome\r\n".encode())
                    elif command == "NICK" and registered:
                        target = value.lstrip(":")
                        self.control_frames.append((line, label))
                        if target == "Taken":
                            self.send(conn, f"{tag}:local 433 {nick} {target} :Already in use\r\n".encode())
                        elif target in ("Held", "Silent"):
                            self.held.append((conn, target, label))
                        elif self.labels and target in ("SplitAckFirst", "SplitEventFirst"):
                            if target == "SplitAckFirst":
                                self.send(conn, f"{tag}:local ACK\r\n".encode())
                                self.rename_reply(conn, target)
                            else:
                                self.rename_reply(conn, target)
                                self.send(conn, f"{tag}:local ACK\r\n".encode())
                        else:
                            self.rename_reply(conn, target, label)
                    if command == "AWAY":
                        self.control_frames.append((line, label))
                        reason = value[1:] if value.startswith(":") else value
                        self.away[conn] = reason
                        if reason == "SilentAway":
                            self.silent_away.add(conn)
                            continue
                        if reason == "FailRefused":
                            self.send(conn, f"{tag}:local FAIL AWAY REFUSED :Explicit refusal\r\n".encode())
                        elif reason == "Refused":
                            self.send(conn, f"{tag}:local 461 {nick} AWAY :Refused\r\n".encode())
                        else:
                            if not reason and conn in self.silent_away:
                                self.send(conn, f":local 301 {nick} Peer :private WHOIS away\r\n:local 306 {nick} :late set\r\n:local 461 {nick} AWAY :old shared error\r\n:local FAIL AWAY REFUSED :old shared refusal\r\n".encode())
                                self.silent_away.remove(conn)
                            numeric = "306" if reason else "305"
                            self.send(conn, f"{tag}:local {numeric} {nick} :Away status changed\r\n".encode())
                    if command == "JOIN":
                        target = value.split(" ", 1)[0].lstrip(":")
                        if target not in self.held_joins:
                            self.confirm(conn, target)
                    elif command == "PART" and value.split(" ", 1)[0] not in self.held_parts:
                        self.send(conn, f":{nick}!test@localhost PART {value}\r\n".encode())
                    elif command == "TOPIC":
                        self.send(conn, f":local 331 {nick} {value.lstrip(':')} :No topic\r\n".encode())
                    elif command == "PING":
                        self.send(conn, f":local PONG local :{value.lstrip(':')}\r\n".encode())
                    elif command == "PRIVMSG":
                        self.message_labels[value] = label
                        if value.endswith((" :\x01ACTION refused action\x01", " :\x01ACTION   refused action\x01",
                                           " :\x01ACTION unicode\u2028refused action\u2029body\x01", " :/nick Alice", " :/nick APILiteral")):
                            self.send(conn, f"{tag}:local 404 {nick} #send :Action refused\r\n".encode())
                            continue
                        for other in list(self.connections):
                            if other not in self.closed and (other is not conn or self.echo):
                                self.send(other, f":{nick}!test@localhost {line}\r\n".encode())
                    elif command == "QUIT":
                        self.send(conn, b"ERROR :Closing\r\n")
                        break
        except (OSError, UnicodeError):
            pass
        finally:
            conn.close()
            with self.changed:
                self.closed.append(conn)
                self.changed.notify_all()


def open_view(client, generation="commands"):
    servers = client.command("catalog.list")["data"]["servers"]
    selected = next(server for server in servers if channel_conversations(server))
    server, channel = selected["key"], channel_conversations(selected)[0]["id"]
    result = client.command("conversation.open", server=server, conversation=channel, generation=generation)
    check(result["type"] == "result", result)
    return server, channel


def api_case(executable, directory, labels):
    with closing(CommandIrc(labels)) as irc:
        values = prepare(executable, directory, irc, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            with closing(Client(BASE, cookie, CONTEXT)) as client:
                client.socket.settimeout(12)
                server, channel = open_view(client)
                scope = dict(server=server, generation="commands")
                for nick in ("", "two nicks", "#channel", "a,b", "a*", "a@host", "a\x01", "a\r\n", "a" * 505):
                    result = client.command("irc.nick", **scope, nickname=nick)
                    check(result["error"]["code"] == "invalid_content", result)
                check(client.command("irc.nick", server=server, generation="old", nickname="Forged")["error"]["code"] == "stale_scope", "Old selection accepted")
                check(client.command("irc.nick", **scope, nickname="Taken")["data"]["state"] == "refused", "Nickname refusal missing")
                ident = uuid.uuid4().hex
                client.send_submission(server, channel, ident, "after refusal")
                settled(client, server, channel, ident, "sent")
                check(("Collector", "PRIVMSG #send :after refusal") in irc.wire_messages(), "Refusal changed identity or disconnected")
                check(client.command("irc.nick", **scope, nickname="Renamed")["data"]["state"] == "confirmed", "Rename not confirmed")
                client.send_submission(server, channel, uuid.uuid4().hex, "/nick literal API")
                irc.wait("Renamed", "PRIVMSG #send :/nick literal API")
                # Confirm mention matching and authoritative roster after the own NICK.
                irc.send(conn, b":Peer!test@localhost PRIVMSG #send :Renamed hello\r\n")
                ping(irc, conn, "Renamed", "renamed-mention")
                with closing(sqlite3.connect(archive)) as db:
                    check(db.execute("SELECT mention FROM Log WHERE message='Renamed hello'").fetchone() == (1,), "New nickname not used for mentions")
                roster = client.command("members.open", server=server, channel=channel, generation="commands")["data"]
                check("Renamed" in [row["nickname"] for row in roster["members"]], roster)
                # One shared connection slot across sockets; scope replacement retires queued work.
                client.send_request("held", "irc.nick", params=dict(scope, nickname="Held"))
                eventually(lambda: irc.held, "Held control not dispatched")
                with closing(Client(BASE, cookie, CONTEXT)) as other:
                    open_view(other, "other")
                    check(other.command("irc.nick", server=server, generation="other", nickname="Overlap")["data"]["state"] == "busy", "Connection slot not shared")
                irc.rename_reply(*irc.held.pop(0))
                check(client.result("held")["data"]["state"] == "confirmed", "Held nickname not confirmed")
                if labels:
                    for target in ("SplitAckFirst", "SplitEventFirst"):
                        check(client.command("irc.nick", **scope, nickname=target)["data"]["state"] == "confirmed", "Separate ACK/own NICK did not confirm")
                    # A retired label cannot satisfy a new held request.
                    old_label = irc.control_frames[-1][1]
                    client.send_request("delayed-label", "irc.nick", params=dict(scope, nickname="Held"))
                    eventually(lambda: bool(irc.held), "Delayed-label request absent")
                    irc.send(conn, f"@label={old_label} :local ACK\r\n".encode())
                    ping(irc, conn, irc.names[conn], "old-label-ignored")
                    client.command("catalog.list")
                    check("delayed-label" not in client.results, "Old ACK completed a newer request")
                    irc.rename_reply(*irc.held.pop(0))
                    check(client.result("delayed-label")["data"]["state"] == "confirmed", "New label/own event did not settle")
                # HTTP remains literal too.
                token = csrf(cookie)
                _, _, plain = submit(cookie, token, "/away HTTP literal")
                completed(cookie, plain)
                irc.wait("Held", "PRIVMSG #send :/away HTTP literal")
                _, _, plain = submit(cookie, token, "/join #http-literal")
                completed(cookie, plain)
                irc.wait("Held", "PRIVMSG #send :/join #http-literal")
                check(not any(line.startswith("JOIN ") and "#http-literal" in line for _, line in irc.frames),
                      "Plain HTTP send was parsed as a join")
            with closing(Client(BASE, cookie, CONTEXT)) as client:
                client.socket.settimeout(12)
                server, channel = open_view(client, "timeout")
                scope = dict(server=server, generation="timeout")
                check(client.command("irc.nick", **scope, nickname="Silent")["data"]["state"] == "unconfirmed", "Write or silence confirmed a control")
                # Refuse indistinguishable retries before IRC, but keep fresh targets usable.
                before = len(irc.control_frames)
                check(client.command("irc.nick", **scope, nickname="Silent")["data"]["state"] == "unconfirmed", "Ambiguous retry accepted")
                check(len(irc.control_frames) == before, "Ambiguous retry reached IRC")
                check(client.command("irc.nick", **scope, nickname="Fresh")["data"]["state"] == "confirmed", "Timeout disabled an unrelated nickname")
            irc.send(conn, b"ERROR :reconnect\r\n")
            eventually(lambda: len(irc.connections) >= 2, "Reconnect absent")
            irc.wait("Collector", "JOIN :#send")
            check(irc.names[irc.connections[-1]] == "Collector", "Runtime nickname changed saved profile")
    print("PASS: nickname wire, refusal/send, mentions/roster, literal legacy API, busy, timeout and saved-profile reconnect", labels)


def away_case(executable, directory, labels):
    with closing(CommandIrc(labels)) as a, closing(CommandIrc(labels)) as b:
        values = prepare(executable, directory, a, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, a, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            second = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, second, "connect")
            b.wait("OtherNick", "NICK :OtherNick")
            with closing(Client(BASE, cookie, CONTEXT)) as client:
                server, channel = open_view(client, "away")
                scope = dict(server=server, generation="away")
                for reason in ("bad\0", "bad\r", "bad\n", "bad\x01", "x" * 505):
                    check(client.command("irc.away", **scope, reason=reason)["error"]["code"] == "invalid_content", "Bad away reason accepted")
                check(client.command("irc.away", **scope, reason="Back after  lunch")["data"]["state"] == "confirmed", "Away not confirmed")
                check(a.away.get(conn) == "Back after  lunch", "Away reason lost internal spaces")
                check(client.command("irc.away", **scope, reason="")["data"]["state"] == "confirmed", "Return not confirmed")
                check(a.control_frames[-1][0] == "AWAY", "Away clear was not parameterless")
                check(client.command("irc.away", **scope, reason="Refused")["data"]["state"] == "refused", "Away refusal not attributed")
                check(client.command("irc.away", **scope, reason="FailRefused")["data"]["state"] == "refused", "Explicit FAIL AWAY not attributed")
                client.socket.settimeout(12)
                check(client.command("irc.away", **scope, reason="SilentAway")["data"]["state"] == "unconfirmed", "Silent AWAY incorrectly confirmed")
                check(client.command("irc.away", **scope, reason="")["data"]["state"] == "confirmed", "Late set/WHOIS/shared errors defeated a clear")
                check(client.command("irc.away", server=second, generation="away", reason="wrong server")["error"]["code"] == "stale_scope", "Cross-server control accepted")
                check(not b.control_frames, "Away affected the other server")
                # Server-level controls still work from a left channel's selected history.
                check(request("POST", "/part", dict(channel=channel, csrf=token), cookie)[0] == 303, "Leave failed")
                a.wait("Collector", "PART #send :Leaving")
                ping(a, conn, "Collector", "after-part")
                check(client.command("irc.away", **scope, reason="")["data"]["state"] == "confirmed", "Left channel disabled server command")
                client.command("irc.away", **scope, reason="")
                before = len(a.connections)
                a.send(conn, b"ERROR :new away lifetime\r\n")
                eventually(lambda: len(a.connections) > before, "Away reconnect missing")
                ping(a, a.connections[-1], "Collector", "away-reconnect")
                check(a.connections[-1] not in a.away, "Away replayed on the next connection")
                with closing(sqlite3.connect(archive)) as db:
                    check(db.execute("SELECT count(*) FROM OutgoingSubmission").fetchone()[0] == 0, "Control became a chat submission")
    print("PASS: away full reason, parameterless clear, refusal, selected-server isolation, left channel and reconnect lifetime", labels)


def browser_case(executable, directory, channel):
    with closing(CommandIrc()) as irc, closing(CommandIrc()) as other:
        marker, wrong_key, correct_key = (uuid.uuid4().hex for _ in range(3))
        irc.held_joins.update(("#race", "#new-key"))
        irc.held_parts.add("#Shared")
        values = prepare(executable, directory, irc, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn:
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD,
                       SUDA_JOIN_MARKER=marker, SUDA_WRONG_KEY=wrong_key, SUDA_CORRECT_KEY=correct_key)
            with subprocess.Popen(["node", str(Path(__file__).with_suffix(".cjs")), channel], env=env,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8") as process:
                try:
                    for line in process.stdout:
                        command, *args = json.loads(line)
                        if command == "frames":
                            result = [line for nick, line in irc.frames if line.startswith(("NICK ", "PRIVMSG "))]
                        elif command == "echo":
                            irc.echo = args[0]
                            result = None
                        elif command == "disconnect":
                            eventually(lambda: bool(irc.held), "Control absent before disconnect")
                            irc.send(conn, b"ERROR :controlled IRC loss\r\n")
                            irc.held.clear()
                            result = None
                        elif command == "reconnected":
                            eventually(lambda: len(irc.connections) >= 2 and irc.names.get(irc.connections[-1]) == "Collector", "IRC did not recover")
                            result = None
                        elif command == "pending-control":
                            eventually(lambda: bool(irc.held), "Browser control not dispatched")
                            result = None
                        elif command == "release":
                            eventually(lambda: bool(irc.held), "Browser control not on wire")
                            irc.rename_reply(*irc.held.pop(0))
                            result = None
                        elif command == "join-setup":
                            cookie = login(values)
                            token = csrf(cookie)
                            server = add_profile(cookie, token, other.port, archive)
                            checked_control(cookie, token, server, "connect")
                            eventually(lambda: bool(other.connections), "Second server did not connect")
                            connection = other.connections[-1]
                            eventually(lambda: other.names.get(connection) == "OtherNick", "Second server did not register")
                            ping(other, connection, "OtherNick", "registered")
                            other.send(connection, b":local 005 OtherNick CHANTYPES=#~ :channel types\r\n"
                                                   b":OtherPeer!test@localhost PRIVMSG OtherNick :second server peer\r\n")
                            ping(other, connection, "OtherNick", "second-peer")
                            with closing(sqlite3.connect(archive)) as db:
                                peer, = db.execute("SELECT idx FROM Conversation WHERE serverName=? AND kind='peer'", (server,)).fetchone()
                            result = {"server": server, "peer": str(peer)}
                        elif command == "join-types":
                            types, = args
                            active = other.connections[-1]
                            other.send(active, f":local 005 OtherNick CHANTYPES={types} :channel types\r\n".encode())
                            ping(other, active, "OtherNick", "updated-channel-types")
                            result = None
                        elif command == "join-frames":
                            result = [[line for _, line in local.frames if line.startswith(("JOIN ", "PART "))]
                                      for local in (irc, other)]
                        elif command == "join-refuse":
                            target, conversation = args
                            active = irc.connections[-1]
                            nick = irc.names[active]
                            irc.wait(nick, f"JOIN {target} :{wrong_key}" if target == "#race" else f"JOIN :{target}")
                            irc.send(active, f":local 475 {nick} {target} :Wrong channel key\r\n".encode())
                            cookie = login(values)
                            eventually(lambda: "key" in membership(cookie, conversation).lower(), "Key refusal not processed")
                            result = None
                        elif command == "join-confirm":
                            target, conversation = args
                            active = irc.connections[-1]
                            irc.wait(irc.names[active], f"JOIN {target} :{correct_key}")
                            irc.held_joins.remove(target)
                            irc.confirm(active, target)
                            cookie = login(values)
                            eventually(lambda: membership(cookie, conversation) == "Joined", "Protected retry did not join")
                            result = None
                        elif command == "join-stored-key":
                            with closing(sqlite3.connect(archive)) as db:
                                stored = db.execute("SELECT key FROM ChannelKey WHERE conversationId=?", (args[0],)).fetchone()
                            result = stored == (wrong_key,)
                        else:
                            raise AssertionError(command)
                        process.stdin.write(json.dumps(result) + "\n")
                        process.stdin.flush()
                    check(process.wait(timeout=15) == 0, "Composer browser case failed")
                finally:
                    if process.poll() is None:
                        process.kill()
                        process.wait()
            with closing(sqlite3.connect(archive)) as db:
                check(not any(marker in line for line in db.iterdump()), "Composer join argument reached private storage")
        check_logs(directory, [marker, wrong_key, correct_key])
    print("PASS: normal composer nickname, local rejection, slash escaping and newer-draft preservation")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel", default="chrome")
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-only", action="store_true", help="Run the native composer browser checks without repeating the API cases")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-composer-commands-") as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        for labels in (() if args.browser_only else (False, True)):
            directory = root / str(labels)
            directory.mkdir()
            # Certificates are shared; fixture data and logs remain per case.
            for name in ("cert.pem", "key.pem"):
                (directory / name).write_bytes((root / name).read_bytes())
            api_case(args.executable.resolve(), directory, labels)
            away = root / ("away-" + str(labels))
            away.mkdir()
            for name in ("cert.pem", "key.pem"):
                (away / name).write_bytes((root / name).read_bytes())
            away_case(args.executable.resolve(), away, labels)
        browser = root / "browser"
        browser.mkdir()
        for name in ("cert.pem", "key.pem"):
            (browser / name).write_bytes((root / name).read_bytes())
        browser_case(args.executable.resolve(), browser, args.browser_channel)
