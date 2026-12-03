"""Check keyed web JOIN, key correction and handling of private IRC parameters."""

import argparse
from contextlib import closing
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import tempfile
import uuid

from fixture_sql import connect_archive
from channel_join import JoinIrc, available, composer_join, joined_id, membership
from channel_routing import check_messages, response_json
from stage1_integration import certificate, check
from stage1_send import SendingIrc, csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


class KeyIrc(JoinIrc):
    def __init__(self, required):
        self.required = required
        self.pending = set()
        self.attempts = []
        super().__init__()

    def confirm(self, conn, arguments):
        channel, _, key = arguments.partition(" ")
        key = key.removeprefix(":")
        if self.names[conn] != "Collector" or channel not in self.required:
            return super().confirm(conn, channel)
        self.attempts.append((channel, key))
        if key != self.required[channel]:
            self.send(conn, f":local 475 Collector {channel} :Wrong channel key {key}\r\n".encode())
        elif channel not in self.pending:
            SendingIrc.confirm(self, conn, channel)


def post_key(cookie, token, name, key):
    return request("POST", "/join", {"csrf": token, "name": name, "key": key}, cookie)


def no_keys(values, keys):
    for value in values:
        check(not any(key in value for key in keys), "A key appeared outside the IRC JOIN or private storage")


def check_logs(directory, keys):
    logs = [directory / "last-output.txt", *(directory / "logs").glob("**/*")]
    no_keys((path.read_text(encoding="utf-8", errors="replace") for path in logs if path.is_file()), keys)


def entry_case(executable, directory, certs, browser_channel):
    wrong, correct = uuid.uuid4().hex, "k:" + uuid.uuid4().hex
    irc = KeyIrc({"#private": correct, "#browser-key": correct})
    irc.pending.add("#private")
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            status, _, page = request(path="/channels", cookie=cookie)
            check(status == 200 and any('type="password"' in field and 'name="key"' in field
                                        for field in re.findall(r"<input\b[^>]*>", page)), "No private key input")
            check(request("POST", "/join?key=" + wrong, {"name": "#private", "csrf": token}, cookie)[0] == 400,
                  "A key in the URL was accepted")
            for invalid in ("one two", "one,two", "bad\r\n", "구" * 180):
                check(post_key(cookie, token, "#private", invalid)[0] == 400, "Invalid channel key was accepted")
            check(not irc.attempts, "An invalid key reached IRC")
            response = post_key(cookie, token, "#private", wrong)
            channel = joined_id(response)
            no_keys([str(response)], [wrong, correct])
            eventually(lambda: "key" in membership(cookie, channel).lower(), "No channel key refusal")
            check(not available(cookie, channel), "An incorrect key enabled the composer")
            no_keys([membership(cookie, channel), request(path="/channels", cookie=cookie)[2],
                     request(path="/history?conversation=" + channel, cookie=cookie)[2],
                     str(response_json(cookie, "/send-availability?conversation=" + channel))], [wrong, correct])
            with closing(connect_archive(Path(values["data_path"]) / "Archive.db")) as db:
                server, = db.execute("SELECT serverName FROM ServerProfile").fetchone()
                status, _, feedback = composer_join(cookie, token, "#PRIVATE", server)
                check(status == 409 and f'/channels#retry-join-{channel}' in feedback, "Composer retry bypassed the protected form")
                no_keys([feedback], [wrong, correct])
                ping(irc, conn, "Collector", "protected-retry")
                check(irc.attempts == [("#private", wrong)] and "key" in membership(cookie, channel).lower(),
                      "Rejected composer retry changed the IRC attempt or refusal")
                check(db.execute("SELECT key FROM ChannelKey WHERE conversationId=?", (channel,)).fetchone() == (wrong,),
                      "Composer retry removed the saved key")
            check(joined_id(post_key(cookie, token, "#private", correct)) == channel, "Correcting the key changed the ID")
            joined_id(post_key(cookie, token, "#private", correct))
            ping(irc, conn, "Collector", "waiting")
            check(irc.attempts == [("#private", wrong), ("#private", correct)], "Duplicate or incorrect keyed JOIN")
            check(not available(cookie, channel), "Key alone enabled sending")
            SendingIrc.confirm(irc, conn, "#private")
            irc.send(conn, f":local 324 Collector #private +k {correct}\r\n".encode())
            irc.send(conn, f":Oper!p@localhost MODE #private +k {correct}\r\n".encode())
            ping(irc, conn, "Collector", "confirmed")
            check(available(cookie, channel), "Confirmed keyed membership unavailable")
            no_keys([request(path="/history?conversation=" + channel, cookie=cookie)[2],
                     str(response_json(cookie, f"/updates?conversation={channel}&after=0&revision=0"))], [wrong, correct])
            short_key = joined_id(post_key(cookie, token, "#short", "a"))
            eventually(lambda: available(cookie, short_key), "Short channel key failed")
            irc.send(conn, b":Pat!p@localhost PRIVMSG #private :an ordinary chat message\r\n")
            ping(irc, conn, "Collector", "unrelated-chat")
            check_messages(cookie, "/history?conversation=" + channel, ["an ordinary chat message"])
            if browser_channel:
                env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD,
                           SUDA_WRONG_KEY=wrong, SUDA_CORRECT_KEY=correct)
                subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser_channel], env=env, check=True, timeout=60)
        check_logs(directory, [wrong, correct])
    finally:
        irc.close()
    print("PASS: wrong key, corrected key on same channel, own JOIN gate and secret-free pages and logs")


def restore_case(executable, directory, certs):
    old, dev, ops = (uuid.uuid4().hex for _ in range(3))
    expected = [("#dev", dev), ("~ops", ops)]
    irc = KeyIrc(dict(expected))
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            irc.send(conn, b":local 005 Collector CHANTYPES=#~ :options\r\n")
            ping(irc, conn, "Collector", "channel-types")
            cookie = login(values)
            token = csrf(cookie)
            identities = {}
            rejected = joined_id(post_key(cookie, token, "#dev", old))
            eventually(lambda: "key" in membership(cookie, rejected).lower(), "Missing initial key refusal")
            archive = Path(values["data_path"]) / "Archive.db"
            with closing(connect_archive(archive)) as db, db:
                for operation in ("INSERT", "UPDATE"):
                    db.execute(f"CREATE TRIGGER blocked_{operation} BEFORE {operation} ON ChannelKey"
                               " BEGIN SELECT RAISE(FAIL,'private storage unavailable'); END")
            previous = len(irc.attempts)
            check(post_key(cookie, token, "#dev", dev)[0] == 503, "Unsaved key correction was accepted")
            check(post_key(cookie, token, "#new", ops)[0] == 503, "Unsaved keyed membership was accepted")
            ping(irc, conn, "Collector", "unsaved-key")
            check(len(irc.attempts) == previous and not any(line.startswith("#new") for line in irc.joins()),
                  "Storage failure sent a JOIN")
            with closing(connect_archive(archive)) as db, db:
                check(db.execute('SELECT key FROM ChannelKey WHERE conversationId=?', (rejected,)).fetchone() == (old,),
                      "Failed correction replaced the durable key")
                check(db.execute("SELECT count(*) FROM Conversation WHERE kind='channel' AND target='#new'").fetchone() == (0,),
                      "Failed key storage left an orphan membership")
                for operation in ("INSERT", "UPDATE"):
                    db.execute(f"DROP TRIGGER blocked_{operation}")
            for name, key in expected:
                identities[name] = joined_id(post_key(cookie, token, name, key))
                eventually(lambda: available(cookie, identities[name]), "Keyed join was not confirmed")
            check(rejected == identities["#dev"], "Key correction created a new record")
            # Reopening an already joined channel cannot change its working credential.
            check(joined_id(post_key(cookie, token, "#dev", old)) == rejected, "Duplicate join changed the channel")
            sign_out(cookie)
            previous = len(irc.attempts)
            connections = len(irc.connections)
            irc.send(conn, b"ERROR :test reconnect\r\n")
            eventually(lambda: len(irc.connections) > connections and len(irc.attempts) >= previous + 2,
                       "Keyed channels did not return on reconnect", timeout=12)
            check(sorted(irc.attempts[previous:]) == expected, "Reconnect used stale or mis-scoped credentials")
        check_logs(directory, [old, dev, ops])
        previous = len(irc.attempts)
        with web_server(executable, directory, irc, values) as conn:
            eventually(lambda: len(irc.attempts) >= previous + 2, "Restart required an open browser")
            check(sorted(irc.attempts[previous:]) == expected, "Restart mixed up or lost channel keys")
            irc.send(conn, b":local 005 Collector CHANTYPES=#~ :options\r\n")
            for name, _ in expected:
                irc.send(conn, f":Peer!p@localhost PRIVMSG {name} :collected in {name}\r\n".encode())
            ping(irc, conn, "Collector", "read-after-restart")
            cookie = login(values)
            for name, _ in expected:
                check_messages(cookie, "/history?conversation=" + identities[name], [f"collected in {name}"])
        check_logs(directory, [old, dev, ops])
        archive.rename(directory / "previous-archive.db")
        previous = len(irc.attempts)
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            channel = joined_id(post_key(cookie, csrf(cookie), "#dev", ""))
            eventually(lambda: "key" in membership(cookie, channel).lower(), "Fresh channel unexpectedly reused a key")
            check(irc.attempts[previous:] == [("#dev", "")], "Fresh archive reused an old membership credential")
        check_logs(directory, [old, dev, ops])
    finally:
        irc.close()
    print("PASS: two keyed memberships restore after reconnect and restart, with unattended collection")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel", help="Exercise the key entry and correction forms in Chromium")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-keyed-join-") as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        entry, restore = root / "entry", root / "restore"
        entry.mkdir()
        restore.mkdir()
        entry_case(args.executable.resolve(), entry, root, args.browser_channel)
        restore_case(args.executable.resolve(), restore, root)
