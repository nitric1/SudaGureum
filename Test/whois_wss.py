"""Normal authenticated WSS/IRC/browser WHOIS acceptance. Run only after workspace handoff."""
import argparse
from contextlib import closing, suppress
import json
import os
from pathlib import Path
import sqlite3
import ssl
import subprocess
import tempfile
import time
from uuid import uuid4

from fixture_sql import connect_archive
from channel_join import join, joined_id, available
from server_connections import checked_control
from members_wss import names, roster, select
from stage1_integration import LocalIrc, certificate, check, config_text, write_config
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, sign_out, web_server, request
from stage3_history import prepare
from stage3_setup import PASSWORD, setup
from wss_client import Client, UpgradeRejected

DETAILS = ["lookup-private-user", "lookup-private-host", "lookup-private-real", "lookup-private-account", "lookup-private-away"]


class WhoisIrc(LocalIrc):
    def __init__(self, labels=False):
        self.labels, self.names, self.queries = labels, {}, []
        super().__init__()

    def read(self, conn):
        user_seen = registered = False
        try:
            with conn.makefile("rb") as stream:
                for raw in stream:
                    line = raw.decode().rstrip("\r\n")
                    label = ""
                    if line.startswith("@"):
                        tags, _, line = line.partition(" ")
                        label = dict(item.partition("=")[::2] for item in tags[1:].split(";")).get("label", "")
                    command, _, value = line.partition(" ")
                    if command == "NICK":
                        self.names[conn] = value.lstrip(":")
                    elif command == "USER":
                        user_seen = True
                    nick = self.names.get(conn)
                    with self.changed:
                        self.frames.append((nick, line))
                        if command == "WHOIS":
                            self.queries.append((conn, label, value))
                        self.changed.notify_all()
                    if command == "CAP" and value == "LS :302" and self.labels:
                        self.send(conn, b":local CAP * LS :batch labeled-response\r\n")
                    elif command == "CAP" and value.startswith("REQ ") and self.labels:
                        self.send(conn, f":local CAP * ACK :{value[4:].lstrip(':')}\r\n".encode())
                    if nick and user_seen and not registered:
                        registered = True
                        self.send(conn, f":local 001 {nick} :Welcome\r\n".encode())
                    if command == "JOIN":
                        self.send(conn, f":{nick}!test@localhost JOIN {value}\r\n".encode())
                    elif command == "PING":
                        self.send(conn, f":local PONG local :{value.lstrip(':')}\r\n".encode())
                    elif command == "TOPIC":
                        self.send(conn, f":local 331 {nick} {value.lstrip(':')} :No topic\r\n".encode())
                    elif command == "PRIVMSG":
                        self.send(conn, f":{nick}!test@localhost {line}\r\n".encode())
                    elif command == "QUIT":
                        self.send(conn, b"ERROR :Closing link\r\n")
                        break
        except (OSError, UnicodeError):
            pass
        finally:
            conn.close()
            with self.changed:
                self.closed.append(conn)
                self.changed.notify_all()

    def query(self, index):
        eventually(lambda: len(self.queries) > index, "WHOIS did not reach native IRC dispatch")
        return self.queries[index]

    def reply(self, index, *, kind="success", optional=True, batch=False, end=True):
        conn, label, nick = self.query(index)
        tag = f"@label={label} " if label else ""
        lines = []
        if batch and label:
            self.send(conn, f"{tag}:local BATCH +lookup{index} labeled-response\r\n".encode())
            tag = f"@batch=lookup{index} "
        recipient = self.names[conn]
        if kind == "unknown":
            lines.append(f"401 {recipient} {nick} :private unknown detail")
        elif kind == "overflow":
            lines.extend(f"319 {recipient} {nick} :#{'x' * 300}" for _ in range(33))
        else:
            lines.append(f"311 {recipient} {nick} {DETAILS[0]} {DETAILS[1]} * :{DETAILS[2]} <&>")
            if optional:
                lines += [f"312 {recipient} {nick} private-server :description",
                          f"330 {recipient} {nick} {DETAILS[3]} :logged in",
                          f"301 {recipient} {nick} :{DETAILS[4]}"]
        if end:
            lines.append(f"318 {recipient} {nick} :End")
        self.send(conn, "".join(f"{tag}:local {line}\r\n" for line in lines).encode())
        if batch and label:
            self.send(conn, f":local BATCH -lookup{index}\r\n".encode())


def target(client, scope, nick="Peer"):
    snapshot = roster(client, scope)
    member = next(item for item in snapshot["members"] if item["nickname"] == nick)
    check(member["member"] and len(member["member"]) == 32, "Missing opaque member token")
    return dict(scope, membership=snapshot["membership"], member=member["member"])


def lookup(client, ident, params):
    client.send_request(ident, "members.whois", params=params)


def code(envelope, expected):
    check(envelope["type"] == "error" and envelope["error"]["code"] == expected, envelope)


def no_saved_details(directory, values):
    for database in Path(values["data_path"]).glob("*.db"):
        with closing(connect_archive(database)) as db:
            text = "\n".join(db.iterdump())
            check(not any(item in text for item in DETAILS), f"WHOIS detail persisted in {database.name}")
    for file in directory.rglob("*"):
        if file.is_file() and (file.suffix == ".log" or "SudaGureum" in file.name or file.name == "last-output.txt"):
            text = file.read_bytes().decode(errors="replace")
            check(not any(item in text for item in DETAILS), f"WHOIS detail logged in {file.name}")


def protocol_case(executable, directory, certs, labels):
    irc = WhoisIrc(labels)
    clients = []
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            channel = joined_id(join(cookie, token, "#send"))
            checked_control(cookie, token, values["irc_server_name"], "stop")
            checked_control(cookie, token, values["irc_server_name"], "connect")
            eventually(lambda: len(irc.connections) >= 2 and available(cookie, channel), "Replacement client did not join")
            conn = irc.connections[-1]
            names(irc, conn, "#send", ["Peer", "Other"])
            context = ssl._create_unverified_context()
            client = Client("https://localhost:44444", cookie, context)
            other = Client("https://localhost:44444", cookie, context)
            clients += [client, other]
            for item in clients:
                item.socket.settimeout(12)
            scope = select(client, values["irc_server_name"], channel, "lookup")
            other_scope = select(other, values["irc_server_name"], channel, "other-tab")
            other.command("account.open", generation="other-account-view")
            params = target(client, scope)
            check(int(params["membership"]) >= 2, "Fixture did not advance the public roster ID after client replacement")
            target(other, other_scope)
            check(not irc.queries, "Opening/paging a roster sent WHOIS")
            code(client.command("members.whois", **dict(params, nickname="*")), "invalid_request")
            code(client.command("members.whois", **dict(params, member="Peer,Other")), "whois_stale")
            lookup(client, "first", params)
            _, label, native = irc.query(0)
            check(native == "Peer" and bool(label) == labels, "Wrong native WHOIS target or label")
            lookup(client, "busy", params)
            code(client.result("busy"), "whois_busy")
            irc.reply(0, batch=labels)
            result = client.result("first")
            check(result["type"] == "result" and result["data"]["member"] == params["member"] and
                  result["data"]["whois"]["account"] == DETAILS[3] and result["data"]["whois"]["away"] == DETAILS[4], result)
            check(len(json.dumps(result, ensure_ascii=False).encode()) <= 8192, "Serialized WHOIS exceeds bound")
            other.command("catalog.list")
            check(not other.results and not any(item in json.dumps(other.events) for item in DETAILS),
                  "Private lookup reached another socket/account subscription")
            time.sleep(1.05)
            lookup(client, "minimal", params); irc.query(1); irc.reply(1, optional=False)
            check("account" not in client.result("minimal")["data"]["whois"], "Missing optional value invented")

            # The token survives unrelated arrivals and changes on rename and reuse.
            irc.send(conn, b":Visitor!u@h JOIN #send\r\n")
            ping(irc, conn, "Collector", "unrelated")
            check(target(client, scope)["member"] == params["member"], "Unrelated arrival replaced a stable token")
            irc.send(conn, b":Peer!u@h NICK Renamed\r\n")
            ping(irc, conn, "Collector", "renamed")
            renamed = target(client, scope, "Renamed")
            check(renamed["member"] != params["member"], "Rename retained old member token")
            irc.send(conn, b":Renamed!u@h PART #send\r\n:Peer!u@h JOIN #send\r\n")
            ping(irc, conn, "Collector", "reuse")
            replacement = target(client, scope)
            check(replacement["member"] not in {params["member"], renamed["member"]}, "Departure/nick reuse restored token")
            code(client.command("members.whois", **params), "whois_stale")
            time.sleep(1.05)
            lookup(client, "timeout", replacement); irc.query(2)
            started = time.monotonic()
            code(client.result("timeout"), "whois_timeout")
            check(time.monotonic() - started < 9, "WHOIS deadline exceeded")
            if not labels:
                code(client.command("members.whois", **replacement), "whois_draining")
            # Old reply while drained cannot publish a result. Its terminator permits a new action.
            irc.reply(2)
            ping(irc, conn, "Collector", "drained")
            time.sleep(1.05)  # The refused draining action also used the socket acceptance interval.
            lookup(client, "after-drain", replacement); irc.query(3); irc.reply(3, kind="unknown")
            code(client.result("after-drain"), "whois_not_found")
            time.sleep(1.05)
            lookup(client, "overflow", replacement); irc.query(4); irc.reply(4, kind="overflow")
            code(client.result("overflow"), "whois_overflow")
            time.sleep(1.05)
            lookup(client, "revoked", replacement); irc.query(5)
            sign_out(cookie)
            irc.reply(5)
            client.socket.settimeout(3)
            try:
                client.result("revoked")
                raise AssertionError("Revoked session received private result")
            except EOFError:
                pass
            except OSError as failure:
                check(not isinstance(failure, TimeoutError), "Revocation did not close the pending socket")
        no_saved_details(directory, values)
    finally:
        for client in clients:
            with suppress(OSError):
                client.dispose()
        irc.close()
    print(f"PASS: normal WSS WHOIS ({'labelled' if labels else 'plain'}), privacy, token reuse, bounds, drain and revocation")



def startup_case(executable, directory, certs):
    irc = WhoisIrc(False)
    client = None
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        # First startup seeds the real saved profile through normal initialization.
        with web_server(executable, directory, irc, values):
            pass
        with closing(connect_archive(Path(values["data_path"]) / "Archive.db")) as db, db:
            db.execute('UPDATE ServerProfile SET startupCommands=? WHERE userId=? AND serverName=?',
                       ("WHOIS Peer", values["user_id"], values["irc_server_name"]))
        with web_server(executable, directory, irc, values) as conn:
            irc.query(0)  # Native startup write completed before automatic JOIN.
            cookie = login(values)
            channel = joined_id(join(cookie, csrf(cookie), "#send"))
            names(irc, conn, "#send", ["Peer", "Other"])
            client = Client("https://localhost:44444", cookie, ssl._create_unverified_context())
            scope = select(client, values["irc_server_name"], channel, "startup-overlap")
            params = target(client, scope)
            code(client.command("members.whois", **params), "whois_startup_overlap")
            check(len(irc.queries) == 1, "Browser query overlapped the unfinished startup tail")
            time.sleep(1.05)
            lookup(client, "distinct-startup", target(client, scope, "Other")); irc.query(1); irc.reply(1)
            check(client.result("distinct-startup")["type"] == "result", "Unrelated startup query disabled distinct WHOIS")
            irc.reply(0)
            ping(irc, conn, "Collector", "startup-drained")
            time.sleep(1.05)
            lookup(client, "after-startup", params); irc.query(2); irc.reply(2)
            check(client.result("after-startup")["type"] == "result", "Terminated startup still blocked lookup")
        no_saved_details(directory, values)
    finally:
        if client:
            with suppress(OSError):
                client.dispose()
        irc.close()
    print("PASS: normal WSS refuses a written-but-unfinished startup WHOIS and permits explicit retry after 318")



def startup_feedback_case(executable, directory, certs, labels):
    irc = WhoisIrc(labels)
    client = None
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values):
            pass
        with closing(connect_archive(Path(values["data_path"]) / "Archive.db")) as db, db:
            db.execute('UPDATE ServerProfile SET startupCommands=? WHERE userId=? AND serverName=?',
                       ("PRIVMSG Peer :startup hello", values["user_id"], values["irc_server_name"]))
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            channel = joined_id(join(cookie, csrf(cookie), "#send"))
            names(irc, conn, "#send", ["Peer", "Other"])
            client = Client("https://localhost:44444", cookie, ssl._create_unverified_context())
            scope = select(client, values["irc_server_name"], channel, "startup-feedback")
            peer = target(client, scope)
            if not labels:
                code(client.command("members.whois", **peer), "whois_startup_overlap")
                check(not irc.queries, "Same-target startup PRIVMSG allowed plain WHOIS")
                time.sleep(1.05)
                params = target(client, scope, "Other")
            else:
                params = peer
            lookup(client, "generic-overlap", params); irc.query(0)
            irc.send(conn, b":local 401 Collector Peer :delayed ordinary startup feedback\r\n")
            ping(irc, conn, "Collector", "generic-overlap")
            client.command("catalog.list")
            check("generic-overlap" not in client.results, "Generic startup 401 falsely completed WHOIS")
            irc.reply(0, batch=labels)
            check(client.result("generic-overlap")["type"] == "result", "Unrelated generic startup feedback altered lookup")
        no_saved_details(directory, values)
    finally:
        if client:
            with suppress(OSError):
                client.dispose()
        irc.close()
    print(f"PASS: startup generic 401 remains separate from {'labelled' if labels else 'distinct plain'} WHOIS")


def expiry_case(executable, directory, certs):
    irc = WhoisIrc(True)
    client = None
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        values["web_session_lifetime_sec"] = 3
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            channel = joined_id(join(cookie, csrf(cookie), "#send"))
            names(irc, conn, "#send", ["Peer"])
            client = Client("https://localhost:44444", cookie, ssl._create_unverified_context())
            scope = select(client, values["irc_server_name"], channel, "expiry")
            lookup(client, "expired", target(client, scope)); irc.query(0)
            time.sleep(3.1)
            irc.reply(0)
            client.socket.settimeout(3)
            try:
                client.result("expired")
                raise AssertionError("Expired session received private result")
            except EOFError:
                pass
            except OSError as failure:
                check(not isinstance(failure, TimeoutError), "Expiry did not close the pending socket")
        no_saved_details(directory, values)
    finally:
        if client:
            with suppress(OSError):
                client.dispose()
        irc.close()
    print("PASS: session expiry suppresses private lookup delivery")



def account_server_scope_case(executable, directory, certs):
    # Account setup intentionally supports one account per installation. Exercise
    # two real disposable installations serially without adding a second listener.
    prior_tokens, prior_cookie, prior_user = [], None, None
    for account in range(2):
        run = directory / f"owner-{account}"; run.mkdir()
        a, b = WhoisIrc(True), WhoisIrc(True)
        clients = []
        try:
            values = config_text(run, a.port, False, "Collector", "#send")
            values.update(user_id=f"whois-owner-{account}", data_path=str(run / "data"),
                          ssl_certificate_file=str(certs / "cert.pem"), ssl_private_key_file=str(certs / "key.pem"))
            write_config(run / "test.conf", values)
            check(setup(executable, run, PASSWORD + "\n" + PASSWORD + "\n").returncode == 0, "Account setup failed")
            with web_server(executable, run, a, values) as conn_a:
                cookie = login(values); token = csrf(cookie)
                first = joined_id(join(cookie, token, "#send"))
                names(a, conn_a, "#send", ["Peer"])
                if prior_user:
                    check(request("POST", "/login", {"user_id": prior_user, "password": PASSWORD})[0] == 401,
                          "A foreign installation account entered the configured account's process")
                    try:
                        stale = Client("https://localhost:44444", prior_cookie, ssl._create_unverified_context())
                    except UpgradeRejected as denied:
                        check(denied.status == 401, "Old account session had wrong denial")
                    else:
                        stale.dispose(); raise AssertionError("Previous account session survived restart")
                fields = dict(display_name="Second network", host="127.0.0.1", port=str(b.port),
                              nickname="Collector", csrf=token)
                check(request("POST", "/server/add", fields, cookie)[0] == 303, "Second server add failed")
                one = Client("https://localhost:44444", cookie, ssl._create_unverified_context())
                clients.append(one)
                catalog = one.command("catalog.list")["data"]["servers"]
                second_server = next(item["key"] for item in catalog if item["key"] != values["irc_server_name"])
                checked_control(cookie, token, second_server, "connect")
                second = joined_id(request("POST", "/join", dict(csrf=token, server=second_server, name="#send"), cookie))
                eventually(lambda: available(cookie, second), "Second network never joined")
                conn_b = b.connections[-1]; names(b, conn_b, "#send", ["Peer"])
                two = Client("https://localhost:44444", cookie, ssl._create_unverified_context()); clients.append(two)
                scope_a = select(one, values["irc_server_name"], first, "network-a")
                scope_b = select(two, second_server, second, "network-b")
                params_a, params_b = target(one, scope_a), target(two, scope_b)
                check(params_a["membership"] != params_b["membership"], "Two local join IDs did not get distinct public roster IDs")
                code(one.command("members.whois", **dict(params_a, member=params_b["member"])), "whois_stale")
                for foreign in prior_tokens:
                    code(one.command("members.whois", **dict(params_a, member=foreign)), "whois_stale")
                check(not a.queries and not b.queries, "Foreign server/account token reached IRC")
                lookup(one, "private-a", params_a); a.query(0); a.reply(0)
                result_a = one.result("private-a")
                check(result_a["type"] == "result" and result_a["data"]["server"] == scope_a["server"] and
                      result_a["data"]["membership"] == params_a["membership"], "Network A result has wrong scope")
                two.command("account.open", generation="sibling-account")
                two.command("catalog.list")
                check("private-a" not in two.results and not any(item in json.dumps(two.events) for item in DETAILS),
                      "Network A details reached a sibling socket/account broadcast")
                lookup(two, "private-b", params_b); b.query(0); b.reply(0)
                result_b = two.result("private-b")
                check(result_b["type"] == "result" and result_b["data"]["server"] == scope_b["server"] and
                      result_b["data"]["membership"] == params_b["membership"], "Network B result has wrong public/native scope")
                time.sleep(1.05)
                lookup(one, "retired-a", params_a); a.query(1)
                select(one, second_server, second, "switched-network")
                a.reply(1)
                one.command("catalog.list")
                check("retired-a" not in one.results, "Switched server received a retired private lookup")
                prior_tokens = [params_a["member"], params_b["member"]]
                prior_cookie, prior_user = cookie, values["user_id"]
            no_saved_details(run, values)
        finally:
            for client in clients:
                with suppress(OSError):
                    client.dispose()
            a.close(); b.close()
    print("PASS: two real installation accounts serially, two same-channel networks each, public/native IDs, foreign token/session and switched-socket isolation")


def browser_case(executable, directory, certs, channel, *, composer=False):
    irc = WhoisIrc(True)
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            cid = joined_id(join(cookie, csrf(cookie), "#send"))
            if composer:
                irc.send(conn, b":local 005 Collector CASEMAPPING=rfc1459 :supported\r\n")
            names(irc, conn, "#send", ["[Peer]" if composer else "Peer", "Other"])
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD,
                       SUDA_TEST_COOKIE=cookie, SUDA_TEST_CHANNEL=cid)
            script = Path(__file__).with_name("whois_composer.cjs" if composer else "whois_wss.cjs")
            with subprocess.Popen(["node", str(script), channel],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, encoding="utf-8", env=env) as process:
                try:
                    for line in process.stdout:
                        command, *args = json.loads(line)
                        result = None
                        if command == "count":
                            result = len(irc.queries)
                        elif command == "reply":
                            irc.reply(args[0], kind=args[1] if len(args) > 1 else "success", batch=True)
                        elif command == "target":
                            result = irc.query(args[0])[2]
                        elif command == "names":
                            names(irc, conn, "#send", args)
                            ping(irc, conn, "Collector", "names-" + uuid4().hex)
                        elif command == "irc":
                            irc.send(conn, ("\r\n".join(args) + "\r\n").encode())
                            ping(irc, conn, "Collector", "browser-" + uuid4().hex)
                        else:
                            raise AssertionError(command)
                        process.stdin.write(json.dumps(result) + "\n"); process.stdin.flush()
                    check(process.wait(timeout=15) == 0, "WHOIS browser failed")
                finally:
                    if process.poll() is None:
                        process.kill()
        no_saved_details(directory, values)
    finally:
        irc.close()
    if composer:
        print("PASS: composer WHOIS token, desktop/mobile details and focus, readiness, retired reply and draft recovery")
    else:
        print("PASS: normal Chrome private details, held provisional refresh, different-row selection, stale token/reply, storage and reconnect")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    parser.add_argument("--case", action="append", choices=["plain", "labelled", "startup", "expiry", "feedback-plain", "feedback-labelled", "scope", "browser", "composer"])
    args = parser.parse_args()
    if args.case and {"browser", "composer"}.intersection(args.case) and not args.browser_channel:
        parser.error("--browser-channel is required for the browser and composer cases")
    with tempfile.TemporaryDirectory(prefix="suda-whois-") as tmp:
        root = Path(tmp)
        certs = root / "certificates"; certs.mkdir(); certificate(certs, "openssl")
        cases = [
            ("plain", lambda d: protocol_case(args.executable.resolve(), d, certs, False)),
            ("labelled", lambda d: protocol_case(args.executable.resolve(), d, certs, True)),
            ("startup", lambda d: startup_case(args.executable.resolve(), d, certs)),
            ("expiry", lambda d: expiry_case(args.executable.resolve(), d, certs)),
            ("feedback-plain", lambda d: startup_feedback_case(args.executable.resolve(), d, certs, False)),
            ("feedback-labelled", lambda d: startup_feedback_case(args.executable.resolve(), d, certs, True)),
            ("scope", lambda d: account_server_scope_case(args.executable.resolve(), d, certs)),
        ]
        if args.browser_channel:
            cases.append(("browser", lambda d: browser_case(args.executable.resolve(), d, certs, args.browser_channel)))
            cases.append(("composer", lambda d: browser_case(args.executable.resolve(), d, certs, args.browser_channel, composer=True)))
        for name, run in cases:
            if args.case and name not in args.case:
                continue
            directory = root / name; directory.mkdir()
            run(directory)



if __name__ == "__main__":
    main()
