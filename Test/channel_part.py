"""Exercise web departure, archive access and queued sends against loopback IRC."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, ExitStack
import os
from pathlib import Path
import re
import ssl
import subprocess
import tempfile
import uuid

from fixture_sql import connect_archive
from channel_join import available, join, joined_id, membership
from channel_routing import check_messages, response_json, submit_to
from keyed_join import post_key
from stage1_integration import certificate, check
from stage1_send import csrf, selected_conversation
from stage2_integration import eventually, ping
from stage2_outcomes import FeedbackIrc
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD
from stage5_collection import application
from wss_client import Client


class PartIrc(FeedbackIrc):
    def __init__(self):
        self.held = set()
        super().__init__()

    def confirm(self, conn, arguments):
        channel = arguments.split(" ", 1)[0]
        if channel not in self.held:
            super().confirm(conn, channel)

    def targets(self, command):
        with self.changed:
            return [line.split()[1].lstrip(":") for nick, line in self.frames
                    if nick == "Collector" and line.startswith(command + " ")]

    def confirm_part(self, conn, channel):
        self.send(conn, f":Collector!p@localhost PART {channel} :leaving\r\n".encode())


def part(cookie, token, channel):
    return request("POST", "/part", {"channel": str(channel), "csrf": token}, cookie)


def state(cookie, channel, expected):
    eventually(lambda: membership(cookie, channel).lower().startswith(expected.lower()), "Expected membership " + expected)


def rendered_revision(cookie, channel):
    status, _, page = request(path="/history?conversation=" + channel, cookie=cookie)
    match = re.search(r'<form id="leave-channel"[^>]*data-membership-revision="([^"]+)"', page)
    check(status == 200 and match is not None, "Missing rendered saved membership revision")
    return match[1]


def composer_part(cookie, token, channel, revision):
    return request("POST", "/part", dict(channel=channel, csrf=token, mode="composer",
                                         membership_revision=revision), cookie)[0]


def saved_membership(archive, channel):
    with closing(connect_archive(archive)) as db:
        return tuple(db.execute(f"SELECT * FROM {table} WHERE conversationId = ? ORDER BY rowid",
                                (channel,)).fetchall()
                     for table in ("ChannelMembership", "ChannelKey", "CollectionGap"))


def check_stale_part(irc, conn, archive, cookie, channel, revision, label):
    before = saved_membership(archive, channel)
    parts = irc.targets("PART")
    check(composer_part(cookie, csrf(cookie), channel, revision) == 409, "A stale /part succeeded")
    ping(irc, conn, "Collector", label)
    check(saved_membership(archive, channel) == before and irc.targets("PART") == parts,
          "A stale /part changed the membership, key, gaps or IRC state")


def composer_revision_case(executable, directory, certs):
    from conversation_wss import opened, until
    from members_wss import names, page

    with closing(PartIrc()) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        server = values["irc_server_name"]
        with web_server(executable, directory, irc, values) as conn:
            cookie, older_tab = login(values), login(values)
            token = csrf(cookie)
            channel = joined_id(post_key(cookie, token, "#revision", uuid.uuid4().hex))
            state(cookie, channel, "Joined")
            old_revision = rendered_revision(older_tab, channel)
            duplicate = request("POST", "/join", dict(server=server, name="#REVISION", csrf=token, mode="composer"), cookie)
            check(joined_id(duplicate) == channel and rendered_revision(cookie, channel) == old_revision,
                  "Duplicate keyless composer join changed the observed membership")
            payload = dict(channel=channel, csrf=token)
            for extra in ({"mode": "composer"}, {"membership_revision": old_revision},
                          {"mode": "native", "membership_revision": old_revision},
                          {"mode": "composer", "membership_revision": old_revision, "argument": "#other"}):
                check(request("POST", "/part", payload | extra, cookie)[0] == 400, "Invalid composer form accepted")
            check(composer_part(cookie, "wrong", channel, old_revision) == 403, "Composer PART lacks CSRF")

            irc.send(conn, b":Peer!p@localhost PRIVMSG Collector :private fixture\r\n")
            ping(irc, conn, "Collector", "peer-fixture")
            with closing(connect_archive(archive)) as db:
                peer = str(db.execute("SELECT idx FROM Conversation WHERE kind='peer' AND target='Peer'").fetchone()[0])
            check(composer_part(cookie, token, peer, old_revision) == 404, "Peer reference accepted by PART")
            first = selected_conversation(cookie)
            check_stale_part(irc, conn, archive, cookie, channel, rendered_revision(cookie, first), "wrong-channel-revision")

            check(joined_id(part(cookie, token, channel)) == channel, "Native leave did not redirect")
            state(cookie, channel, "Leaving")
            leaving = rendered_revision(cookie, channel)
            check(leaving != old_revision, "Deselect did not retire the revision")
            check(composer_part(cookie, token, channel, leaving) == 409, "Leaving membership accepted /part")
            irc.confirm_part(conn, "#revision")
            state(cookie, channel, "Archived")
            check(rendered_revision(cookie, channel) == leaving, "IRC departure rotated the saved revision")
            check(composer_part(cookie, token, channel, leaving) == 409, "Archived membership accepted /part")

            replacement = uuid.uuid4().hex
            rejoin = request("POST", "/rejoin", dict(channel=channel, csrf=token, key=replacement), cookie)
            check(joined_id(rejoin) == channel, "Keyed rejoin changed the conversation")
            irc.wait("Collector", "JOIN #revision :" + replacement)
            state(cookie, channel, "Joined")
            current = rendered_revision(cookie, channel)
            check(current not in (old_revision, leaving), "Reselect reused a prior revision")
            check_stale_part(irc, conn, archive, older_tab, channel, old_revision, "stale-before-restart")

        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            irc.wait("Collector", "JOIN #revision :" + replacement)
            state(cookie, channel, "Joined")
            revision = rendered_revision(cookie, channel)
            check(revision != current, "Restart reused the membership revision")
            check_stale_part(irc, conn, archive, cookie, channel, current, "stale-after-restart")

            with ExitStack() as clients:
                url = "https://127.0.0.1:44444"
                tls = ssl._create_unverified_context()
                client = clients.enter_context(closing(Client(url, cookie, tls)))
                roster_client = clients.enter_context(closing(Client(url, cookie, tls)))
                view = opened(client, "revision", server, channel, "revision-view")
                check(view["state"]["membership"]["membership_revision"] == revision, "HTTPS and WSS revisions disagree")
                scope = dict(server=server, channel=channel, generation="roster-view")
                opened(roster_client, "roster", server, channel, "roster-view")
                names(irc, conn, "#revision", ["Collector", "Alice"])
                before_roster = page(roster_client, scope)
                irc.send(conn, b":Bob!p@localhost JOIN :#revision\r\n")
                ping(irc, conn, "Collector", "roster-churn")
                after_roster = page(roster_client, scope)
                check(before_roster["state"] == after_roster["state"] == "ready" and
                      before_roster["revision"] != after_roster["revision"] and
                      any(member["nickname"] == "Bob" for member in after_roster["members"]), "Roster did not change")
                check(rendered_revision(cookie, channel) == revision, "Roster churn rotated the saved revision")
                with ThreadPoolExecutor(max_workers=2) as pool:
                    statuses = sorted(pool.map(lambda _: composer_part(cookie, token, channel, revision), range(2)))
                check(statuses == [204, 409], "Concurrent /part requests did not consume exactly one revision")
                eventually(lambda: irc.targets("PART") == ["#revision"], "Unexpected PART writes")
                departed = until(client, lambda data: data["state"]["membership"]["state"] == "leaving")
                check(departed["state"]["membership"]["membership_revision"] != revision, "Live state retained the consumed revision")
    print("PASS: C2 revision at render and on WSS, stale keyed rejoin and restart, roster churn and duplicate /part")


def composer_cancel_case(executable, directory, certs):
    from server_connections import checked_control

    with closing(PartIrc()) as irc:
        irc.held.update(("#joining", "#stopped"))
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        server = values["irc_server_name"]
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            old_key, new_key = uuid.uuid4().hex, uuid.uuid4().hex
            joining = joined_id(post_key(cookie, token, "#joining", old_key))
            irc.wait("Collector", "JOIN #joining :" + old_key)
            state(cookie, joining, "Joining")
            joining_revision = rendered_revision(cookie, joining)
            irc.send(conn, b":local 475 Collector #joining :Key required\r\n")
            state(cookie, joining, "Join refused")
            check(rendered_revision(cookie, joining) == joining_revision, "IRC refusal rotated the revision")
            refused = saved_membership(archive, joining)
            keyless = request("POST", "/join", dict(server=server, name="#JOINING", csrf=token, mode="composer"), cookie)
            check(keyless[0] == 409 and rendered_revision(cookie, joining) == joining_revision and
                  saved_membership(archive, joining) == refused, "Blocked keyless retry changed saved membership")
            check(joined_id(request("POST", "/rejoin", dict(channel=joining, csrf=token, key=new_key), cookie)) == joining,
                  "Retry with explicit key changed the conversation")
            irc.wait("Collector", "JOIN #joining :" + new_key)
            state(cookie, joining, "Joining")
            current = rendered_revision(cookie, joining)
            check(current != joining_revision, "The protected retry did not replace the revision")
            check_stale_part(irc, conn, archive, cookie, joining, joining_revision, "stale-key-retry")
            check(composer_part(cookie, token, joining, current) == 204 and not irc.targets("PART"),
                  "Canceling an unconfirmed JOIN failed or parted immediately")
            irc.send(conn, b":local 475 Collector #joining :Late key refusal\r\n")
            state(cookie, joining, "Archived")

            stopped = joined_id(join(cookie, token, "#stopped"))
            irc.wait("Collector", "JOIN :#stopped")
            state(cookie, stopped, "Joining")
            stopped_revision = rendered_revision(cookie, stopped)
            checked_control(cookie, token, server, "stop")
            state(cookie, stopped, "Server stopped")
            check(rendered_revision(cookie, stopped) == stopped_revision, "Stopping IRC rotated the saved revision")
            check(composer_part(cookie, token, stopped, stopped_revision) == 204, "Stopped desired membership rejected /part")
            state(cookie, stopped, "Archived")
            checked_control(cookie, token, server, "connect")
            eventually(lambda: len(irc.connections) >= 2 and irc.targets("JOIN").count("#send") == 2, "IRC did not reconnect")
            ping(irc, irc.connections[-1], "Collector", "reconnected-after-cancel")
            check(irc.targets("JOIN").count("#joining") == 2 and irc.targets("JOIN").count("#stopped") == 1 and
                  not irc.targets("PART"), "Canceled memberships reappeared on the wire")
    print("PASS: C2 saved key retry, cancel while joining or stopped, and absence after reconnect")


def leave_case(executable, directory, certs):
    irc = PartIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            first = joined_id(join(cookie, token, "#send"))
            other = joined_id(post_key(cookie, token, "#leave", uuid.uuid4().hex))
            state(cookie, other, "Joined")
            page = request(path="/history?conversation=" + other, cookie=cookie)[2]
            check('action="/part"' in page, "No way to leave from the channel page")
            revoked = login(values)
            revoked_token = csrf(revoked)
            sign_out(revoked)
            check(part(revoked, revoked_token, other)[0] == 401, "A revoked session could leave")
            check(part(cookie, "0" * 64, other)[0] == 403, "Missing CSRF protection")
            for target in ("0", "1x", "999999"):
                check(part(cookie, token, target)[0] in (400, 404), "Invalid channel reference accepted")
            with closing(connect_archive(archive)) as db, db:
                db.execute("CREATE TRIGGER reject_key_clear BEFORE DELETE ON ChannelKey"
                           " BEGIN SELECT RAISE(FAIL,'fixture key write failure'); END")
            revision = rendered_revision(cookie, other)
            check(composer_part(cookie, token, other, revision) == 503, "Unsaved departure was accepted")
            check(rendered_revision(cookie, other) == revision, "Failed transaction retired the saved revision")
            with closing(connect_archive(archive)) as db, db:
                check(db.execute('SELECT desiredMembership FROM ChannelMembership WHERE conversationId=?', (other,)).fetchone() == (1,),
                      "Failed transaction changed the durable choice")
                db.execute("DROP TRIGGER reject_key_clear")
            check(available(cookie, other) and not irc.targets("PART"), "Failed leave changed IRC membership")
            irc.send(conn, b":Peer!p@localhost PRIVMSG #leave :history to keep\r\n")

            written, queued = uuid.uuid4().hex, uuid.uuid4().hex
            def result(identifier):
                return response_json(cookie, f"/submission?id={identifier}&conversation={other}")["state"]

            check(submit_to(cookie, token, other, written, "already written") in (200, 202), "Send failed")
            barrier = irc.barrier(0)
            check(submit_to(cookie, token, other, queued, "held behind response") in (200, 202), "Queue failed")
            with ThreadPoolExecutor(max_workers=2) as pool:
                for result_id in pool.map(lambda _: joined_id(part(cookie, token, other)), range(2)):
                    check(result_id == other, "Leave redirected to a different record")
            eventually(lambda: irc.targets("PART") == ["#leave"], "Duplicate or missing PART")
            state(cookie, other, "Leaving")
            check(not available(cookie, other) and available(cookie, first), "Leave did not isolate send availability")
            irc.send(conn, b":Peer!p@localhost PART #leave :unrelated\r\n")
            ping(irc, conn, "Collector", "peer-left")
            state(cookie, other, "Leaving")
            check(join(cookie, token, "#LEAVE")[0] == 409, "Join overtook PART confirmation")
            submit_to(cookie, token, other, uuid.uuid4().hex, "stale tab write")
            irc.confirm_part(conn, "#LEAVE")
            state(cookie, other, "Archived")
            irc.pong(conn, barrier)
            eventually(lambda: result(written) == "sent" and result(queued) == "failed", "Incorrect leave/send outcomes")
            check(irc.wire_messages() == [("Collector", "PRIVMSG #leave :already written")], "A queued send escaped")
            with closing(connect_archive(archive)) as db:
                check(db.execute('SELECT desiredMembership FROM ChannelMembership WHERE conversationId=?', (other,)).fetchone() == (0,) and
                      db.execute('SELECT count(*) FROM ChannelKey WHERE conversationId=?', (other,)).fetchone() == (0,),
                      "Membership choice and private key were not cleared together")
            page = request(path="/history?conversation=" + other, cookie=cookie)[2]
            check("history to keep" in page and "Archived" in page, "Left channel lost its history")
            check(joined_id(join(cookie, token, "#leave")) == other, "Explicit join lost the archived identity")
            state(cookie, other, "Joined")
            in_flight = uuid.uuid4().hex
            submit_to(cookie, token, other, in_flight, "written before PART reply")
            second_barrier = irc.barrier(1)
            joined_id(part(cookie, token, other))
            irc.send(conn, b":local 442 Collector #leave :Not on channel\r\n")
            state(cookie, other, "Archived")
            irc.pong(conn, second_barrier)
            eventually(lambda: result(in_flight) in ("sent", "unknown"), "PART refusal was attributed to a written send")
            # Leave the last channel and lose the connection before its PART arrives.
            joined_id(part(cookie, token, first))
            state(cookie, first, "Leaving")
            connections = len(irc.connections)
            irc.send(conn, b"ERROR :before own PART\r\n")
            eventually(lambda: len(irc.connections) > connections, "IRC did not reconnect", timeout=12)
            ping(irc, irc.connections[-1], "Collector", "empty-selection")
            state(cookie, first, "Archived")
            check(irc.targets("JOIN") == ["#send", "#leave", "#leave"], "Departed channel rejoined on reconnect")
        with irc.changed:
            irc.frames.clear()
        with application(executable, directory, values):
            irc.wait("Collector", "NICK :Collector")
            ping(irc, irc.connections[-1], "Collector", "restart-after-last-part")
            cookie = login(values)
            page = request(path="/channels", cookie=cookie)[2]
            check(not irc.targets("JOIN") and 'action="/join"' in page and "#leave" in page, "Empty selection was lost")
            check("history to keep" in request(path="/history?conversation=" + other, cookie=cookie)[2], "Lost archived messages")
    finally:
        irc.close()
    print("PASS: saved PART, key cleanup, stale and queued sends, duplicate leave, archive access and last departure")


def cancel_case(executable, directory, certs):
    irc = PartIrc()
    irc.held.update(("#pending", "#denied-late", "#timer", "#clock", "#refused"))
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            pending = joined_id(join(cookie, token, "#pending"))
            irc.wait("Collector", "JOIN :#pending")
            joined_id(part(cookie, token, pending))
            check(not available(cookie, pending) and not irc.targets("PART"), "Cancel parted before membership existed")
            check(join(cookie, token, "#PENDING")[0] == 409, "An explicit join could consume a stale confirmation")
            irc.send(conn, b":Collector!p@localhost JOIN :#PENDING\r\n")
            eventually(lambda: "#pending" in [name.lower() for name in irc.targets("PART")], "Late own JOIN was not reversed")
            check(not available(cookie, pending), "Late confirmation opened the composer")
            irc.confirm_part(conn, "#pending")
            state(cookie, pending, "Archived")

            denied = joined_id(join(cookie, token, "#denied-late"))
            irc.wait("Collector", "JOIN :#denied-late")
            joined_id(part(cookie, token, denied))
            irc.send(conn, b":local 473 Collector #denied-late :invite only\r\n")
            state(cookie, denied, "Archived")
            check("#denied-late" not in irc.targets("PART"), "Late refusal caused a redundant PART")

            for name in ("#timer", "#clock", "#refused"):
                record = joined_id(join(cookie, token, name))
                irc.wait("Collector", "JOIN :" + name)
                code = 473 if name == "#refused" else 471
                irc.send(conn, f":local {code} Collector {name} :refused\r\n".encode())
                ping(irc, conn, "Collector", "after-" + name[1:])
                if name != "#clock":
                    joined_id(part(cookie, token, record))
                    state(cookie, record, "Archived")
            eventually(lambda: irc.targets("JOIN").count("#clock") > 1, "Unrelated JOIN retry did not run")
            check(irc.targets("JOIN").count("#timer") == 1, "Canceled timer sent another JOIN")
            first = joined_id(join(cookie, token, "#send"))
            irc.send(conn, b"ERROR :offline cancellation\r\n")
            state(cookie, first, "Joining")
            joined_id(part(cookie, token, first))
            state(cookie, first, "Archived")
            eventually(lambda: len(irc.connections) >= 2, "IRC did not reconnect", timeout=12)
            eventually(lambda: irc.targets("JOIN").count("#clock") >= 3, "Desired selection did not rejoin")
            check(irc.targets("JOIN").count("#send") == 1 and irc.targets("JOIN").count("#pending") == 1,
                  "Canceled memberships were restored")
    finally:
        irc.close()
    print("PASS: cancel pending JOIN, reverse late confirmation, cancel retries, refused selection and offline leave")


def identity_case(executable, directory, certs):
    irc = PartIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            irc.send(conn, b":local 005 Collector CASEMAPPING=unknown :options\r\n")
            ping(irc, conn, "Collector", "exact-names")
            ids = {}
            for name in ("#Twin", "#twin"):
                channel = joined_id(join(cookie, token, name))
                ids[name] = channel
                state(cookie, channel, "Joined")
                irc.send(conn, f":Peer!p@localhost PRIVMSG {name} :before {name}\r\n".encode())
                joined_id(part(cookie, token, channel))
                irc.confirm_part(conn, name)
                state(cookie, channel, "Archived")
            irc.send(conn, b":local 005 Collector CASEMAPPING=ascii :options\r\n")
            ping(irc, conn, "Collector", "equivalent-names")

            def rejoin_id(channel):
                return request("POST", "/rejoin", {"channel": channel, "csrf": token}, cookie)

            check(rejoin_id("999999")[0] == 404, "Unknown rejoin target was accepted")
            selected = ids["#twin"]
            stale = login(values)
            stale_token = csrf(stale)
            sign_out(stale)
            check(request("POST", "/rejoin", {"channel": selected, "csrf": stale_token}, stale)[0] == 401,
                  "Revoked session could rejoin")
            check(request("POST", "/rejoin", {"channel": selected, "csrf": "0" * 64}, cookie)[0] == 403,
                  "Rejoin accepted the wrong CSRF token")
            before = len(irc.targets("JOIN"))
            check(joined_id(rejoin_id(selected)) == selected, "Rejoin resolved a different archived identity")
            state(cookie, selected, "Joined")
            check(joined_id(rejoin_id(selected)) == selected, "Repeated rejoin changed the record")
            check(rejoin_id(ids["#Twin"])[0] == 409, "Equivalent archived record replaced the active membership")
            irc.send(conn, b":Peer!p@localhost PRIVMSG #TWIN :after selected rejoin\r\n")
            ping(irc, conn, "Collector", "routed-to-selection")
            check_messages(cookie, "/history?conversation=" + selected, ["before #twin", "after selected rejoin"])
            check_messages(cookie, "/history?conversation=" + ids["#Twin"], ["before #Twin"])
            state(cookie, ids["#Twin"], "Archived")
            check(len(irc.targets("JOIN")) == before + 1, "Repeated rejoin caused multiple JOINs")
    finally:
        irc.close()
    print("PASS: stable archived record selection and message routing after case mapping changes")


def browser_case(executable, directory, certs, browser_channel):
    from server_connections import checked_control

    irc = PartIrc()
    irc.auto_pong = True
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            old_key, new_key = uuid.uuid4().hex, uuid.uuid4().hex
            channel = joined_id(post_key(cookie, csrf(cookie), "#private", old_key))
            state(cookie, channel, "Joined")
            irc.held.add("#private")
            env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD, SUDA_NEW_KEY=new_key)
            with subprocess.Popen(["node", Path(__file__).with_suffix(".cjs"), browser_channel],
                                  env=env, stdout=subprocess.PIPE, text=True) as browser:
                try:
                    for command in browser.stdout:
                        if command.strip() == "confirm PART":
                            check(irc.targets("PART") == ["#private"], "Unexpected browser leave destination")
                            irc.confirm_part(conn, "#private")
                        elif command.strip() == "stop IRC":
                            checked_control(cookie, csrf(cookie), values["irc_server_name"], "stop")
                        elif command.strip() == "confirm JOIN":
                            irc.wait("Collector", "JOIN #private :" + new_key)
                            check(irc.targets("JOIN").count("#private") == 2, "Browser rejoin duplicated IRC JOIN")
                            irc.send(conn, b":Collector!p@localhost JOIN :#private\r\n")
                    check(browser.wait(timeout=10) == 0, "Browser scenario failed")
                finally:
                    if browser.poll() is None:
                        browser.kill()
            check(irc.wire_messages() == [("Collector", "PRIVMSG #private :" + text)
                                          for text in ("before departure", "after return")], "Unexpected browser writes")
            check(irc.targets("PART") == ["#private"], "Stale or stopped browser PART went to IRC")
            with closing(connect_archive(Path(values["data_path"]) / "Archive.db")) as db:
                check(db.execute("SELECT desiredMembership FROM ChannelMembership WHERE conversationId=?", (channel,)).fetchone() == (0,),
                      "The browser did not leave the stopped channel")
    finally:
        irc.close()
    print("PASS: Chrome /part, newer drafts, stale tab after keyed rejoin, stopped and invalid contexts")


def absence_case(executable, directory, certs):
    irc = PartIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        with application(executable, directory, values, clean_exit=False) as process:
            irc.wait("Collector", "JOIN :#send")
            conn = irc.connections[-1]
            cookie = login(values)
            token = csrf(cookie)
            keep_key = uuid.uuid4().hex
            kept = joined_id(post_key(cookie, token, "#kept", keep_key))
            state(cookie, kept, "Joined")
            planned = joined_id(join(cookie, token, "#planned"))
            state(cookie, planned, "Joined")
            path = "/history?conversation=" + planned
            irc.send(conn, b":Peer!p@localhost PRIVMSG #planned :before intentional absence\r\n")
            ping(irc, conn, "Collector", "before-leave")
            with closing(connect_archive(archive)) as db, db:
                anchor = db.execute("SELECT idx FROM Log WHERE conversationId IN (SELECT idx FROM Conversation WHERE kind='channel' AND target='#planned')").fetchone()[0]
                db.execute("CREATE TRIGGER blocked_gap BEFORE INSERT ON CollectionGap BEGIN SELECT RAISE(FAIL,'fixture write failure'); END")
            check(part(cookie, token, planned)[0] == 503 and available(cookie, planned), "Unrecorded absence was accepted")
            with closing(connect_archive(archive)) as db, db:
                db.execute("DROP TRIGGER blocked_gap")
            joined_id(part(cookie, token, planned))
            irc.send(conn, b":Peer!p@localhost PRIVMSG #planned :after collection cutoff\r\n")
            ping(irc, conn, "Collector", "part-still-pending")
            updates_path = f"/updates?after=0&revision=0&conversation={planned}"
            initial = response_json(cookie, updates_path)["gaps"]
            check(len(initial) == 1 and "Planned absence began" in initial[0]["html"], "Missing deliberate absence in live updates")
            check(str(anchor + 1) in initial[0]["html"] and "conversation=" + planned in initial[0]["html"], "Missing scoped anchor")
            check("after collection cutoff" not in request(path=path, cookie=cookie)[2], "Collection continued inside a planned absence")
            check(not response_json(cookie, "/updates?after=0&revision=0&conversation=" + selected_conversation(cookie))["gaps"], "Departure affected another channel")
            process.kill()
            process.wait(timeout=5)
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            irc.wait("Collector", "JOIN #kept :" + keep_key)
            state(cookie, kept, "Joined")
            check("#planned" not in irc.targets("JOIN"), "Restart rejoined a deliberately left channel")
            repeated = response_json(cookie, updates_path)["gaps"]
            check(repeated == initial and initial[0]["html"] in request(path=path, cookie=cookie)[2],
                  "Restart changed the open absence or its history rendering")
            irc.held.add("#planned")
            joined_id(join(cookie, token, "#planned"))
            irc.wait("Collector", "JOIN :#planned")
            check(response_json(cookie, updates_path)["gaps"] == initial, "Unconfirmed rejoin closed the absence")
            irc.held.clear()
            irc.confirm(conn, "#planned")
            state(cookie, planned, "Joined")
            closed = response_json(cookie, updates_path)["gaps"]
            check(len(closed) == 1 and closed[0]["id"] == initial[0]["id"] and "resumed:" in closed[0]["html"].lower(),
                  "Confirmed rejoin did not close the original absence")
            # No new message separates the next outage and the earlier leave.
            irc.held.add("#planned")
            irc.send(conn, b":Op!p@localhost KICK #planned Collector :removed\r\n")
            ping(irc, conn, "Collector", "forced-kick")
            forced = response_json(cookie, updates_path)["gaps"]
            check(len(forced) == 2 and "Collection stopped" in forced[1]["html"] and "absence" not in forced[1]["html"],
                  "KICK was shown as voluntary")
            joined_id(part(cookie, token, planned))
            mixed = response_json(cookie, updates_path)["gaps"]
            check(len(mixed) == 2 and mixed[1]["id"] == forced[1]["id"] and
                  all(label in mixed[1]["html"] for label in ("Collection stopped", "Deliberate absence requested", "Not yet resumed")),
                  "Leave during outage lost the departure or relabeled the preceding outage")
            with closing(connect_archive(archive)) as db:
                rows = db.execute("SELECT reason, afterMessageId, stoppedAt, leftAt, resumedAt FROM CollectionGap WHERE conversationId IN (SELECT idx FROM Conversation WHERE kind='channel' AND target='#planned') ORDER BY idx").fetchall()
                check(len(rows) == 2 and rows[0][:2] == (1, anchor) and rows[1][:2] == (0, anchor) and
                      rows[0][2] == rows[0][3] and rows[0][4] is not None and
                      rows[1][2] <= rows[1][3] and rows[1][4] is None, "Incorrect stored absence boundaries")
            irc.held.clear()
            joined_id(join(cookie, token, "#planned"))
            state(cookie, planned, "Joined")
            irc.send(conn, b":Peer!p@localhost PRIVMSG #planned :after rejoin\r\n")
            ping(irc, conn, "Collector", "resumed-archive")
            check_messages(cookie, path, ["before intentional absence", "after rejoin"])

            # If an earlier outage could not be saved, a successful leave must persist both events.
            with closing(connect_archive(archive)) as db, db:
                db.execute("CREATE TRIGGER blocked_outage BEFORE INSERT ON CollectionGap WHEN NEW.reason=0"
                           " BEGIN SELECT RAISE(FAIL,'fixture outage failure'); END")
            irc.held.add("#planned")
            irc.send(conn, b":Op!p@localhost KICK #planned Collector :again\r\n")
            ping(irc, conn, "Collector", "pending-outage")
            check(part(cookie, token, planned)[0] == 503, "Leave discarded an unsaved outage")
            with closing(connect_archive(archive)) as db, db:
                check(db.execute('SELECT desiredMembership FROM ChannelMembership WHERE conversationId=?', (planned,)).fetchone() == (1,),
                      "Failed leave changed the desired membership")
                db.execute("DROP TRIGGER blocked_outage")
            joined_id(part(cookie, token, planned))
            with closing(connect_archive(archive)) as db:
                pending = db.execute("SELECT reason, leftAt, resumedAt FROM CollectionGap WHERE conversationId IN (SELECT idx FROM Conversation WHERE kind='channel' AND target='#planned') AND resumedAt IS NULL").fetchall()
                check(len(pending) == 1 and pending[0][0] == 0 and pending[0][1] is not None,
                      "Retry lost the original outage or the later leave")
    finally:
        irc.close()
    print("PASS: atomic planned absence, crash recovery, same anchors, no-message rejoin and distinct forced outage")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    parser.add_argument("--browser-channel", help="Exercise leaving and rejoining in the named Chromium channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-web-part-") as temp:
        root = Path(temp)
        certificate(root, args.openssl)
        directory = root / "leave"
        directory.mkdir()
        leave_case(args.executable.resolve(), directory, root)
        directory = root / "cancel"
        directory.mkdir()
        cancel_case(args.executable.resolve(), directory, root)
        directory = root / "identity"
        directory.mkdir()
        identity_case(args.executable.resolve(), directory, root)
        directory = root / "absence"
        directory.mkdir()
        absence_case(args.executable.resolve(), directory, root)
        directory = root / "composer-revision"
        directory.mkdir()
        composer_revision_case(args.executable.resolve(), directory, root)
        directory = root / "composer-cancel"
        directory.mkdir()
        composer_cancel_case(args.executable.resolve(), directory, root)
        if args.browser_channel:
            directory = root / "browser"
            directory.mkdir()
            browser_case(args.executable.resolve(), directory, root, args.browser_channel)
