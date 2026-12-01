"""Deterministic loopback IRC fixture with explicitly held channel controls."""
from dataclasses import dataclass
import time

from stage1_integration import LocalIrc


@dataclass(frozen=True)
class WireCommand:
    connection: object
    nickname: str
    raw: str
    command: str
    params: tuple
    label: str


def parse_wire(raw):
    """Keep exact bytes separately; parse only enough to script controlled replies."""
    line = raw
    label = ""
    if line.startswith("@"):
        tags, separator, line = line.partition(" ")
        if not separator:
            raise ValueError("Tags without a command")
        label = dict(tag.partition("=")[::2] for tag in tags[1:].split(";")).get("label", "")
    command, _, rest = line.partition(" ")
    params = []
    while rest:
        if rest.startswith(":"):
            params.append(rest[1:])
            break
        value, _, rest = rest.partition(" ")
        if value:
            params.append(value)
    return command.upper(), tuple(params), label


class ControlledChannelIrc(LocalIrc):
    """Hold every mutation until the test explicitly confirms/refuses it.

    Reuses LocalIrc's loopback listener, serialized writes and condition variable.
    commands includes tags; frames retains the existing tag-free harness contract.
    queries holds WHOIS for independent completion/interleaving tests.
    """
    def __init__(self, labels=False, members=("Collector", "@+Peer", "Alpha"), auto_names=True, echo=True):
        self.labels = labels
        self.initial_members = tuple(members)
        self.auto_names = auto_names
        self.echo = echo
        self.hold_ping = False
        self.names, self.joined, self.topics = {}, {}, {}
        self.commands, self.controls, self.queries, self.errors = [], [], [], []
        super().__init__()

    def collector(self):
        return next(connection for connection in reversed(self.connections)
                    if self.names.get(connection) == "Collector" and connection not in self.closed)

    def wire_messages(self):
        with self.changed:
            return [(nick, line) for nick, line in self.frames if line.startswith("PRIVMSG ")]

    def _broadcast(self, record, event, *, batch=False):
        with self.changed:
            listeners = [(conn, set(channels)) for conn, channels in self.joined.items()]
        channel = record.params[0]
        for connection, channels in listeners:
            if channel in channels and connection not in self.closed:
                if connection is record.connection:
                    self.reply(record, [event], batch=batch)
                else:
                    self.send(connection, (event + "\r\n").encode())

    def reply(self, record, lines, *, batch=False, label=None):
        """None uses the captured label; '' deliberately emits plain feedback."""
        label = record.label if label is None else label
        if batch and label:
            batch_id = "s2-" + str(self.commands.index(record))
            wire = [f"@label={label} :local BATCH +{batch_id} labeled-response"]
            wire += [f"@batch={batch_id} {line}" for line in lines]
            wire.append(f":local BATCH -{batch_id}")
        else:
            tag = f"@label={label} " if label else ""
            wire = [tag + line for line in lines]
        self.send(record.connection, ("\r\n".join(wire) + "\r\n").encode())

    def confirm(self, record, *, batch=False):
        """Only this method applies a held TOPIC, MODE, INVITE or KICK."""
        author = f":{record.nickname}!test@localhost"
        params = record.params
        if record.command == "TOPIC" and len(params) == 2:
            self.topics[params[0]] = params[1]
            self._broadcast(record, f"{author} TOPIC {params[0]} :{params[1]}", batch=batch)
        elif record.command == "MODE" and len(params) == 3:
            self._broadcast(record, f"{author} MODE {params[0]} {params[1]} {params[2]}", batch=batch)
        elif record.command == "INVITE" and len(params) == 2:
            self.reply(record, [f":local 341 {record.nickname} {params[0]} {params[1]}"], batch=batch)
            # An accepted invite creates no JOIN or member.
        elif record.command == "KICK" and len(params) in (2, 3):
            reason = (" :" + params[2]) if len(params) == 3 else ""
            self._broadcast(record, f"{author} KICK {params[0]} {params[1]}{reason}", batch=batch)
            with self.changed:
                for conn, nickname in self.names.items():
                    if nickname == params[1]:
                        self.joined.get(conn, set()).discard(params[0])
        else:
            raise AssertionError(("Invalid controlled operation", record))

    def refuse(self, record, numeric="482", *, target=None, batch=False, label=None):
        """Permit wrong-target/recipient and retired-label injection via reply()."""
        if target is None:
            target = record.params[1] if record.command == "INVITE" else record.params[0]
        self.reply(record, [f":local {numeric} {record.nickname} {target} :Controlled refusal"],
                   batch=batch, label=label)

    def wait_control(self, index, timeout=8):
        deadline = time.monotonic() + timeout
        with self.changed:
            while len(self.controls) <= index:
                if self.errors:
                    raise AssertionError(self.errors)
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise AssertionError(("Control absent", index, self.commands))
                self.changed.wait(remaining)
            return self.controls[index]

    def read(self, conn):
        registered = user_seen = False
        try:
            with conn.makefile("rb") as stream:
                for raw_bytes in stream:
                    raw = raw_bytes.decode("utf-8").removesuffix("\n").removesuffix("\r")
                    command, params, label = parse_wire(raw)
                    if command == "NICK" and not registered:
                        self.names[conn] = params[0]
                    if command == "USER":
                        user_seen = True
                    nick = self.names.get(conn, "")
                    record = WireCommand(conn, nick, raw, command, params, label)
                    mutation = command in ("INVITE", "KICK") or (
                        command == "TOPIC" and len(params) >= 2) or (
                        command == "MODE" and len(params) >= 2 and params[0].startswith(("#", "&")))
                    with self.changed:
                        self.commands.append(record)
                        self.frames.append((nick, raw.partition(" ")[2] if raw.startswith("@") else raw))
                        if mutation:
                            self.controls.append(record)
                        if command == "WHOIS":
                            self.queries.append(record)
                        self.changed.notify_all()
                    if command == "CAP" and params == ("LS", "302"):
                        capabilities = "batch labeled-response multi-prefix" if self.labels else "multi-prefix"
                        self.send(conn, f":local CAP * LS :{capabilities}\r\n".encode())
                    elif command == "CAP" and params and params[0] == "REQ":
                        self.send(conn, f":local CAP * ACK :{params[-1]}\r\n".encode())
                    if nick and user_seen and not registered:
                        registered = True
                        self.send(conn, (f":local 001 {nick} :Welcome\r\n"
                                         f":local 005 {nick} PREFIX=(ov)@+ CHANMODES=beI,k,l,imnt "
                                         "CASEMAPPING=rfc1459 :supported\r\n").encode())
                    if command == "JOIN":
                        channel = params[0]
                        self.joined.setdefault(conn, set()).add(channel)
                        wire = f":{nick}!test@localhost JOIN {channel}\r\n"
                        if self.auto_names:
                            members = " ".join(self.initial_members)
                            wire += (f":local 353 {nick} = {channel} :{members}\r\n"
                                     f":local 366 {nick} {channel} :End\r\n")
                        self.send(conn, wire.encode())
                    elif command == "PART":
                        self.send(conn, f":{nick}!test@localhost PART {params[0]}\r\n".encode())
                        self.joined.setdefault(conn, set()).discard(params[0])
                    elif command == "TOPIC" and len(params) == 1:
                        text = self.topics.get(params[0], "")
                        line = (f":local 332 {nick} {params[0]} :{text}" if text else
                                f":local 331 {nick} {params[0]} :No topic")
                        self.reply(record, [line])
                    elif command == "PING" and not self.hold_ping:
                        self.send(conn, f":local PONG local :{params[-1]}\r\n".encode())
                    elif command == "PRIVMSG":
                        for other, channels in list(self.joined.items()):
                            if params[0] in channels and other not in self.closed and (other is not conn or self.echo):
                                self.send(other, f":{nick}!test@localhost PRIVMSG {params[0]} :{params[1]}\r\n".encode())
                    elif command == "QUIT":
                        self.send(conn, b"ERROR :Closing\r\n")
                        break
                    # Mutations, WHOIS and startup commands remain held.
        except (OSError, UnicodeError):
            pass
        except Exception as error:
            with self.changed:
                self.errors.append(repr(error))
                self.changed.notify_all()
        finally:
            conn.close()
            with self.changed:
                self.closed.append(conn)
                self.changed.notify_all()

