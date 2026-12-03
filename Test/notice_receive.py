"""Exercise NOTICE receipt through local IRC, HTTPS, and independent WSS."""
import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import re
import ssl
import subprocess
import tempfile

from channel_part import part, state
from conversation_wss import batch, opened
from fixture_sql import connect_archive
from keyed_join import check_logs
from multiple_servers import Network
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, web_server
from stage3_history import prepare, MessageTable
from wss_client import Client

BASE = "https://127.0.0.1:44444"
MIXED = {"history_view": "messages_and_notices"}


def wire(irc, conn, lines, nick="Collector", barrier="receipt-barrier"):
    irc.send(conn, b"".join(line + b"\r\n" for line in lines))
    ping(irc, conn, nick, barrier)


def archive_rows(archive):
    with closing(connect_archive(archive)) as db:
        return db.execute(
            "SELECT Log.idx, Conversation.idx, target, nickname, logType, message, incoming, mention "
            "FROM Log JOIN Conversation ON Conversation.idx = Log.conversationId ORDER BY Log.idx"
        ).fetchall()


def selected(archive, target):
    with closing(connect_archive(archive)) as db:
        return str(db.execute("SELECT idx FROM Conversation WHERE target=?", (target,)).fetchone()[0])


def http_page(cookie, conversation, extra=""):
    status, _, page = request(path=f"/history?conversation={conversation}{extra}", cookie=cookie)
    check(status == 200, status)
    return page, MessageTable(page).archive_ids


def open_client(cookie):
    return closing(Client(BASE, cookie, ssl._create_unverified_context()))


def history_case(executable, directory, browser):
    with closing(Network()) as irc:
        values = prepare(executable, directory, irc, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        server = values["irc_server_name"]
        with web_server(executable, directory, irc, values) as conn:
            wire(irc, conn, [
                b":Alice!real@user PRIVMSG #send :before notices",
                b":Alice!real@user NOTICE #send :room <markup> & text",
                b":Bob!real@user nOtIcE Collector :private while offline",
                b":Alice!real@user NOTICE #absent :filter-unjoined",
                b":Alice!real@user NOTICE Someone :filter-other-target",
                b":Alice!real@user NOTICE #send,Collector :filter-multiple",
                b":Alice!real@user NOTICE @#send :filter-status",
                b":NickServ!service@irc NOTICE Collector :filter-nickserv",
                b":NickServ!service@irc NOTICE #send :filter-nickserv-channel",
                b":local NOTICE #send :filter-server",
                b":Alice!real@user NOTICE Collector :\x01VERSION\x01",
                b":Alice!real@user NOTICE Collector :bad-utf8-\xff",
            ])
            first = archive_rows(archive)
            check([(r[2], r[3], r[4], r[5]) for r in first] == [
                ("#send", "Alice", 5, "before notices"),
                ("#send", "Alice", 4, "room <markup> & text"),
                ("Bob", "Bob", 4, "private while offline"),
            ], first)
            check(not any(line.startswith(("NOTICE ", "PRIVMSG ")) for _, line in irc.frames),
                  "Receipt triggered a reply")
            channel, peer = selected(archive, "#send"), selected(archive, "Bob")
            cookie = login(values)
            with open_client(cookie) as mixed, open_client(cookie) as legacy:
                data = opened(mixed, "start", server, channel, "mixed-start", **MIXED)
                boundary = data["position"]
                check(boundary["message"] == str(first[1][0]) and boundary["history_view"] == MIXED["history_view"], data)
                notice = data["entries"][-1]
                check(set(notice) == {"id", "kind", "direction", "sender", "text", "timestamp"} and
                      notice["kind"] == "notice" and notice["direction"] == "incoming", notice)
                old = opened(legacy, "start", server, channel, "chat")
                check("history_view" not in old["position"] and
                      [e["id"] for e in old["entries"]] == [str(first[0][0])], old)
                crossed = opened(legacy, "cross", server, channel, "legacy-again", position=boundary)
                check(crossed["history"] == "recent" and crossed["reset"] == "history_view_mismatch", crossed)
                crossed = opened(mixed, "cross", server, channel, "mixed-again", position=old["position"], **MIXED)
                check(crossed["history"] == "recent" and crossed["reset"] == "history_view_mismatch", crossed)
                solo = opened(mixed, "peer", server, peer, "peer", **MIXED)
                peer_position = solo["position"]
                check(peer_position["message"] == str(first[2][0]) and len(solo["entries"]) == 1, solo)
                mixed.send_request("bad-read", "conversation.read",
                                   params=dict(server=server, conversation=peer, displayed=str(first[2][0])))
                check(mixed.result("bad-read")["error"]["code"] == "invalid_read_position", "Notice ACK accepted")

            wire(irc, conn, [
                f":Alice!real@user {'NOTICE' if n % 2 else 'PRIVMSG'} #send :entry {n:03}".encode()
                for n in range(104)
            ], barrier="burst-finished")
            with open_client(cookie) as mixed:
                page = opened(mixed, "resume", server, channel, "resume", position=boundary, **MIXED)
                check(page["mode"] == "resumed" and page["more"] and len(page["entries"]) == 50 and
                      page["entries"][-1]["kind"] == "notice", page)
                notice_boundary = page["position"]
                check(notice_boundary["message"] == page["entries"][-1]["id"], page)
            with open_client(cookie) as mixed:
                page = opened(mixed, "resume2", server, channel, "resume2", position=notice_boundary, **MIXED)
                entries = list(page["entries"])
                while page["more"]:
                    page = batch(mixed)
                    entries.extend(page["entries"])
                check([e["text"] for e in entries] == [f"entry {n:03}" for n in range(50, 104)], entries)
                end = page["position"]
            story = archive_rows(archive)
            channel_ids = [str(row[0]) for row in story if row[2] == "#send"]
            page, recent = http_page(cookie, channel)
            check(recent == channel_ids[-100:] and "Notice · Incoming" in page, recent)
            _, earlier = http_page(cookie, channel, "&before=" + recent[0])
            check(earlier == channel_ids[:-100], earlier)
            exact, exact_ids = http_page(cookie, channel, "&message=" + str(first[1][0]))
            check(str(first[1][0]) in exact_ids and "room &lt;markup&gt; &amp; text" in exact and
                  "<markup>" not in exact, "Exact HTTPS notice did not render as literal text")
            status, _, legacy_updates = request(path=f"/updates?conversation={channel}&after={first[0][0]}&revision=0", cookie=cookie)
            check(status == 200 and [message["id"] for message in json.loads(legacy_updates)["messages"]] ==
                  [str(row[0]) for row in story if row[2] == "#send" and row[4] == 5][1:],
                  "Legacy polling skipped chat or included notices")
            with closing(connect_archive(archive)) as db:
                chat_id = db.execute("SELECT MAX(idx) FROM Log WHERE logType=5").fetchone()[0]
                check(db.execute("SELECT readPosition FROM Conversation WHERE idx=?", (peer,)).fetchone() == (0,),
                      "Notice changed peer read position")
                check(not db.execute("SELECT 1 FROM Log WHERE logType=4 AND (mention!=0 OR incoming!=1)").fetchone(),
                      "Wrong notice metadata")
            if browser:
                marker = directory / "peer-subscribed"
                env = dict(os.environ, SUDA_TEST_SESSION=cookie)
                with subprocess.Popen(["node", Path(__file__).with_suffix(".cjs"), browser,
                                       channel, peer, str(chat_id), marker], env=env) as process:
                    try:
                        eventually(lambda: marker.exists() or process.poll() is not None, "Browser did not subscribe")
                        check(marker.exists(), "Browser exited before its mixed subscription")
                        wire(irc, conn, [b":Bob!real@user nOtIcE Collector :live <b>& notice"], barrier="browser-notice")
                        check(process.wait(timeout=45) == 0, "Browser notice checks failed")
                    finally:
                        if process.poll() is None:
                            process.kill()
                story = archive_rows(archive)

        with web_server(executable, directory, irc, values) as conn:
            wire(irc, conn, [b":Alice!real@user NOTICE #send :after restart",
                             b":bOB!real@user NOTICE Collector :peer after restart"], barrier="restart-notices")
            cookie = login(values)
            with open_client(cookie) as mixed:
                page = opened(mixed, "restart", server, channel, "restart", position=end, **MIXED)
                check(page["reset"] == "process_restarted" and page["history"] == "continued" and
                      [e["text"] for e in page["entries"]] == ["after restart"], page)
                solo = opened(mixed, "peer", server, peer, "peer", position=peer_position, **MIXED)
                expected = ["live <b>& notice", "peer after restart"] if browser else ["peer after restart"]
                check([e["text"] for e in solo["entries"]] == expected, solo)
            check(archive_rows(archive)[:len(story)] == story, "Restart rewrote existing archive rows")
            with closing(connect_archive(archive)) as db:
                gap = db.execute("SELECT afterMessageId FROM CollectionGap WHERE conversationId=?", (channel,)).fetchone()
                check(gap == (chat_id,), "A notice became a collection gap anchor")
    check_logs(directory, ["private while offline", "filter-nickserv", "filter-other-target", "live <b>& notice"])
    print("PASS: notice receipt, mixed and legacy history, exact links, chat-only ACKs, and durable notice tails")


def startup_case(executable, directory):
    with closing(Network()) as irc:
        values = prepare(executable, directory, irc, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values):
            pass  # Initialize the archive and its default server profile before editing the fixture.
        with closing(connect_archive(archive)) as db:
            db.execute("UPDATE ServerProfile SET startupCommands=?",
                       ("NOTICE #[protected] :startup-echo\nNOTICE Alice :hello\n"
                        "NOTICE Auth[ :IDENTIFY startup-secret\nJOIN #startupkey :reflected-startup-key",))
            db.commit()
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            server = values["irc_server_name"]
            irc.wait("Collector", "NOTICE #[protected] :startup-echo")
            irc.rename(conn, "Next")
            wire(irc, conn, [
                b":local 005 Next CASEMAPPING=ascii :supported",
                b":Collector!test@localhost NOTICE Next :old-own",
                b":Collector NOTICE Next :unknown-old",
                b":Collector!other@different NOTICE Next :new owner of old nickname",
                b":Alice!else@where NOTICE Next :hello",
                b":Auth{!service@irc NOTICE Next :service acknowledgement",
                b":Other!else@where NOTICE #send :reflect startup-secret",
                b":Other!else@where noTICE Next :reflected-startup-key",
                b":Collector!test@localhost NOTICE Next :old-own",
                b":local FAIL NOTICE CANNOT_SEND #send :refusal",
            ], nick="Next", barrier="late-notices")
            check([row[5] for row in archive_rows(archive)] == ["new owner of old nickname", "hello"], archive_rows(archive))
            irc.hold_join = True
            status, headers, _ = request("POST", "/join", dict(server=server, csrf=csrf(cookie), name="#{protected}"), cookie)
            check(status == 303, status)
            channel = re.search(r"conversation=(\d+)", headers["Location"])[1]
            irc.wait("Next", "JOIN :#{protected}")
            wire(irc, conn, [b":local 403 Next #{protected}"], nick="Next", barrier="ambiguous-join")
            state(cookie, channel, "Joining")
            irc.confirm(conn, "#{protected}")
            state(cookie, channel, "Joined")
            check(part(cookie, csrf(cookie), channel)[0] == 303, "Part failed")
            wire(irc, conn, [b":local 442 Next #{protected} :late startup feedback"], nick="Next", barrier="ambiguous-part")
            state(cookie, channel, "Leaving")
            wire(irc, conn, [b":Next!test@localhost PART #{protected} :confirmed"], nick="Next", barrier="own-part")
            state(cookie, channel, "Archived")
    check_logs(directory, ["startup-secret", "startup-echo", "old-own", "unknown-old", "reflected-startup-key", "service acknowledgement"])
    print("PASS: startup notice echo/credential filtering and late target errors across mapping changes")


def stored_key_case(executable, directory, check_outgoing=None):
    class RestoreIrc(Network):
        restrict_types = False

        def send(self, conn, data):
            if self.restrict_types and data.startswith(b":local 001 "):
                data = b":local 005 Collector CHANTYPES=# :supported\r\n" + data
            super().send(conn, data)

    key = "SavedLegacyChannelKey"
    with closing(RestoreIrc()) as irc:
        values = prepare(executable, directory, irc, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        server = values["irc_server_name"]
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            status, headers, _ = request("POST", "/join",
                                         dict(server=server, csrf=csrf(cookie), name="&retained", key=key), cookie)
            check(status == 303, status)
            legacy = headers["Location"].split("=")[-1]
            state(cookie, legacy, "Joined")
        irc.restrict_types = True
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            state(cookie, legacy, "Join refused")
            wire(irc, conn, [
                f":Other!u@h NOTICE Collector :contains {key}".encode(),
                f":{key}!u@h NOTICE Collector :reflected key as sender".encode(),
            ], barrier="stored-key-filter")
            if check_outgoing:
                check_outgoing(cookie, server, selected(archive, "#send"), key)
            check(not archive_rows(archive), "A refused-restore key reached archive history")
            check(not any(line.startswith(("NOTICE ", "JOIN &retained")) for _, line in irc.frames),
                  "A refused-restore key reached IRC")
            with closing(connect_archive(archive)) as db:
                check(not db.execute("SELECT 1 FROM Conversation WHERE kind='peer'").fetchone(),
                      "A refused-restore key created a peer")
    check_logs(directory, [key])
    print("PASS: stored key from a channel rejected by current CHANTYPES remains private")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="notice-receive-") as temp:
        for name, operation in (("history", lambda d: history_case(args.executable.resolve(), d, args.browser_channel)),
                                ("startup", lambda d: startup_case(args.executable.resolve(), d)),
                                ("restore", lambda d: stored_key_case(args.executable.resolve(), d))):
            directory = Path(temp) / name
            directory.mkdir()
            certificate(directory, args.openssl)
            operation(directory)


if __name__ == "__main__":
    main()
