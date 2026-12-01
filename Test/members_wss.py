"""Shared local IRC and WSS acceptance for the bounded live member roster."""

from contextlib import closing
import json
from pathlib import Path
import ssl
import time
import uuid

from channel_join import JoinIrc, join, joined_id
from channel_part import part, state
from stage1_integration import check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare
from wss_client import conversation_scope, Client


def names(irc, conn, channel, members, end=True, recipient="Collector"):
    chunk = []
    for member in members:
        if chunk and len(' '.join(chunk + [member]).encode()) > 440:
            irc.send(conn, f":local 353 {recipient} = {channel} :{' '.join(chunk)}\r\n".encode())
            chunk = []
        chunk.append(member)
    if chunk:
        irc.send(conn, f":local 353 {recipient} = {channel} :{' '.join(chunk)}\r\n".encode())
    if end:
        irc.send(conn, f":local 366 {recipient} {channel} :End\r\n".encode())
    ping(irc, conn, recipient, "names-" + uuid.uuid4().hex)


def select(client, server, channel, generation="roster"):
    scope = dict(server=server, channel=channel, generation=generation)
    check(client.command("conversation.open", **conversation_scope(scope))["type"] == "result", scope)
    return scope


def page(client, scope, cursor=None):
    result = client.command("members.page" if cursor else "members.open", **scope, **({"cursor": cursor} if cursor else {}))
    check(result["type"] == "result", result)
    check(len(json.dumps(result, ensure_ascii=False).encode()) <= 16384, "Roster page exceeds encoded byte bound")
    check(len(result["data"]["members"]) <= 128, "Roster page exceeds member bound")
    return result["data"]


def roster(client, scope):
    first = current = page(client, scope)
    members = list(first["members"])
    while current["cursor"]:
        current = page(client, scope, current["cursor"])
        check(all(first[key] == current[key] for key in ("membership", "revision", "case_mapping", "count")), current)
        members.extend(current["members"])
    first["members"] = members
    return first


def expect(client, scope, expected):
    result = roster(client, scope)
    check(result["state"] == "ready" and result["count"] == str(len(expected)), result)
    check({member["nickname"] for member in result["members"]} == set(expected), result)
    return result


def protocol_case(executable, directory, certs):
    irc = JoinIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            channel = joined_id(join(cookie, token, "#send"))
            with closing(Client("https://localhost:44444", cookie, ssl._create_unverified_context())) as client:
                check(client.command("members.open", server=values["irc_server_name"], channel=channel, generation="none")["error"]["code"] == "stale_scope", "Roster opened without conversation")
                scope = select(client, values["irc_server_name"], channel)
                initial = roster(client, scope)
                check(initial["state"] == "loading" and initial["count"] is None and not initial["members"], initial)
                irc.send(conn, b":local 353 Collector\r\n:local 353 Wrong = #send :Intruder\r\n"
                         b":local 353 Collector ? #send :Intruder\r\n"
                         b":local 353 Collector = #send :@Collector ALICE Alice Gone Old [Nick] bad!host @ :bad a,b\r\n"
                         b":Gone!u@h PART #send\r\n:Old!u@h NICK New\r\n:Bob!u@h JOIN #send\r\n"
                         b":local 353 Collector = #send :Gone Old Alice {nick} Bob\r\n")
                ping(irc, conn, "Collector", "split")
                check(roster(client, scope)["count"] is None, "Partial NAMES became visible")
                names(irc, conn, "#send", [])
                check(roster(client, scope)["state"] == "loading", "Initial rename did not resynchronize")
                names(irc, conn, "#send", ["ALICE", "New", "Bob", "[Nick]"])
                expect(client, scope, ["Collector", "ALICE", "New", "Bob", "[Nick]"])
                irc.send(conn, b":Bob!u@h NICK Bobby\r\n:op!u@h KICK #send ALICE :bye\r\n:New!u@h QUIT :bye\r\n")
                ping(irc, conn, "Collector", "live-changes")
                expect(client, scope, ["Collector", "Bobby", "[Nick]"])

                # A complete immutable revision survives ordinary changes while paging.
                irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                names(irc, conn, "#send", [f"Member{i:04}" for i in range(530)])
                first = page(client, scope)
                check(first["cursor"] and first["count"] == "531", first)
                irc.send(conn, b":Busy!u@h JOIN #send\r\n:Peer!u@h PRIVMSG #send :chat during roster pages\r\n")
                ping(irc, conn, "Collector", "busy")
                second = page(client, scope, first["cursor"])
                check(second["revision"] == first["revision"] and second["count"] == "531", second)
                check(client.command("members.page", **scope, cursor=first["cursor"])["error"]["code"] == "stale_cursor", "Repeated cursor accepted")
                check(roster(client, scope)["count"] == "532", "New revision was not available")
                first = page(client, scope)
                # CASEMAPPING changes invalidate cursors and rebuild case-distinct keys.
                irc.send(conn, b":local 005 Collector CASEMAPPING=ascii :supported\r\n:[Nick]!u@h JOIN #send\r\n:{Nick}!u@h JOIN #send\r\n")
                ping(irc, conn, "Collector", "ascii")
                check(client.command("members.page", **scope, cursor=first["cursor"])["error"]["code"] == "stale_cursor", "Mapping did not retire cursor")
                result = roster(client, scope)
                check(result["case_mapping"] == "ascii" and result["count"] == "534", result)
                irc.send(conn, b":local 005 Collector CASEMAPPING=rfc1459 :supported\r\n")
                ping(irc, conn, "Collector", "ambiguous")
                check(roster(client, scope)["state"] == "loading", "Ambiguous identities not resynchronized")
                irc.wait("Collector", "NAMES :#send")
                names(irc, conn, "#send", ["Fresh"])
                expect(client, scope, ["Collector", "Fresh"])

                # Mapping can change away and back before coalesced notification
                # delivery; the old cursor still belongs to a retired generation.
                irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                names(irc, conn, "#send", [f"Mapping{i}" for i in range(300)])
                pinned = page(client, scope)
                irc.send(conn, b":local 005 Collector CASEMAPPING=ascii :supported\r\n:local 005 Collector CASEMAPPING=rfc1459 :supported\r\n")
                ping(irc, conn, "Collector", "mapping-returned")
                check(client.command("members.page", **scope, cursor=pinned["cursor"])["error"]["code"] == "stale_cursor", "Returned mapping revived a cursor")
                irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                names(irc, conn, "#send", ["Fresh"])

                # Encoded JSON size, rather than raw nickname bytes, bounds pages.
                irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                escaped = ['"'*120 + '\\'*70 + str(i) for i in range(180)]
                names(irc, conn, "#send", escaped)
                expect(client, scope, ["Collector", *escaped])
                irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                names(irc, conn, "#send", ["Fresh"])

                # Unknown mappings use exact nickname keys.
                irc.send(conn, b":local 005 Collector CASEMAPPING=unknown :supported\r\n:CASE!u@h JOIN #send\r\n:case!u@h JOIN #send\r\n")
                ping(irc, conn, "Collector", "exact")
                unknown = expect(client, scope, ["Collector", "Fresh", "CASE", "case"])
                irc.send(conn, (":local 005 Collector CASEMAPPING=" + "u"*400 + " :supported\r\n").encode())
                ping(irc, conn, "Collector", "large-unknown-mapping")
                normalized = roster(client, scope)
                check(normalized["case_mapping"] == "unknown" and normalized["mapping_generation"] != unknown["mapping_generation"],
                      "Normalizing an unknown mapping hid its scope change")
                other = joined_id(join(cookie, token, "#other"))
                names(irc, conn, "#other", ["Fresh", "Else"])
                irc.send(conn, b":Fresh!u@h QUIT :all channels\r\n")
                ping(irc, conn, "Collector", "cross-channel")
                expect(client, scope, ["Collector", "CASE", "case"])
                new_scope = select(client, scope["server"], other, "other")
                expect(client, new_scope, ["Collector", "Else"])
                check(client.command("members.open", **scope)["error"]["code"] == "stale_scope", "Old generation accepted")
                check(client.command("members.open", **new_scope, extra="x")["error"]["code"] == "invalid_request", "Unknown parameter accepted")
                irc.send(conn, b":Peer!u@h PRIVMSG #other :still collecting\r\n")
                ping(irc, conn, "Collector", "history")
                history = client.command("conversation.open", **conversation_scope(dict(new_scope, generation="history")))["data"]
                check(any(row["text"] == "still collecting" for row in history["entries"]), history)

                # Previously distinct saved channel identities must both retire
                # if the server changes their equivalence relation.
                irc.send(conn, b":local 005 Collector CASEMAPPING=ascii :supported\r\n")
                ping(irc, conn, "Collector", "before-colliding-channels")
                left = joined_id(join(cookie, token, "#map["))
                right = joined_id(join(cookie, token, "#map{"))
                names(irc, conn, "#map[", [f"Left{i}" for i in range(300)])
                names(irc, conn, "#map{", [f"Right{i}" for i in range(300)])
                left_scope = select(client, scope["server"], left, "left")
                left_page = page(client, left_scope)
                with closing(Client("https://localhost:44444", cookie, ssl._create_unverified_context())) as other_client:
                    right_scope = select(other_client, scope["server"], right, "right")
                    right_page = page(other_client, right_scope)
                    irc.send(conn, b":local 005 Collector CASEMAPPING=rfc1459 :supported\r\n")
                    ping(irc, conn, "Collector", "colliding-channels")
                    for reader, selected, pinned in ((client, left_scope, left_page), (other_client, right_scope, right_page)):
                        check(reader.command("members.page", **selected, cursor=pinned["cursor"])["error"]["code"] == "stale_cursor", "Channel collision retained cursor")
                        check(roster(reader, selected)["state"] == "unavailable", "Channel collision retained a live roster")

                from multiple_servers import Network, add_profile, join_dev
                from server_connections import checked_control
                with closing(Network()) as second_irc:
                    other_server = add_profile(cookie, token, second_irc.port, Path(values["data_path"]) / "Archive.db")
                    checked_control(cookie, token, other_server, "connect")
                    second_irc.wait_registered("OtherNick")
                    other_id = join_dev(cookie, token, other_server, "")
                    first_id = join_dev(cookie, token, scope["server"], "")
                    names(irc, conn, "#dev", ["OnlyOnA"])
                    names(second_irc, second_irc.connections[0], "#dev", ["OnlyOnB"], recipient="OtherNick")
                    selected = select(client, scope["server"], first_id, "server-a")
                    expect(client, selected, ["Collector", "OnlyOnA"])
                    selected = select(client, other_server, other_id, "server-b")
                    expect(client, selected, ["OtherNick", "OnlyOnB"])
    finally:
        irc.close()
    output = (directory / "last-output.txt").read_text(encoding="utf-8")
    check('353 :NAMES details omitted.' in output and escaped[0] not in output,
          "Raw NAMES rows appeared in process logs")
    print("PASS: scoped bounded roster pages, malformed/split NAMES, wire-order changes, CASEMAPPING, cross-channel QUIT and chat during paging")


def lifecycle_case(executable, directory, certs):
    irc = JoinIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            token = csrf(cookie)
            channel = joined_id(join(cookie, token, "#send"))
            with closing(Client("https://localhost:44444", cookie, ssl._create_unverified_context())) as client:
                scope = select(client, values["irc_server_name"], channel)
                # Retire an unfinished stream, rejoin, then deliver both old chunks and end.
                names(irc, conn, "#send", ["Retired"], end=False)
                irc.send(conn, b":op!u@h KICK #send Collector :bye\r\n:Collector!u@h JOIN #send\r\n")
                names(irc, conn, "#send", ["Retired", "Stale"])
                result = roster(client, scope)
                check(result["state"] == "unavailable" and not result["members"] and result["count"] is None, result)
                old_conn = conn
                conn.shutdown(2)
                eventually(lambda: len(irc.connections) > 1 and irc.connections[-1] != old_conn, "No replacement connection", timeout=15)
                conn = irc.connections[-1]
                irc.wait("Collector", "JOIN :#send")
                names(irc, conn, "#send", ["Fresh"])
                expect(client, scope, ["Collector", "Fresh"])
                # Deliberate leave clears immediately, before the server's PART.
                part(cookie, token, channel)
                result = roster(client, scope)
                check(result["state"] == "unavailable" and result["count"] is None, result)
                irc.send(conn, b":Collector!u@h PART #send\r\n")
                ping(irc, conn, "Collector", "left")
                state(cookie, channel, "Archived")
                joined_id(join(cookie, token, "#send"))
                names(irc, conn, "#send", ["Again"])
                previous = expect(client, scope, ["Collector", "Again"])
                from server_connections import checked_control
                checked_control(cookie, token, scope["server"], "stop")
                connection_count = len(irc.connections)
                join_count = sum(line == "JOIN :#send" for _, line in irc.frames)
                checked_control(cookie, token, scope["server"], "connect")
                eventually(lambda: len(irc.connections) > connection_count, "Logical client was not replaced", timeout=10)
                conn = irc.connections[-1]
                eventually(lambda: sum(line == "JOIN :#send" for _, line in irc.frames) > join_count,
                           "Replacement client did not request channel membership")
                ping(irc, conn, "Collector", "logical-client-registered")
                names(irc, conn, "#send", ["Again"])
                replacement = expect(client, scope, ["Collector", "Again"])
                check(replacement["membership"] != previous["membership"], "Logical client replacement reused membership scope")
                # Completed old streams do not contaminate a new membership.
                irc.send(conn, b":op!u@h KICK #send Collector :bye\r\n")
                ping(irc, conn, "Collector", "kicked")
                check(roster(client, scope)["count"] is None, "Kick retained count")
    finally:
        irc.close()
    print("PASS: roster clears on self kick, deliberate leave and connection loss; stale unfinished NAMES waits for a fresh connection")


def bounds_case(executable, directory, certs):
    irc = JoinIrc()
    try:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            channel = joined_id(join(cookie, csrf(cookie), "#send"))
            with closing(Client("https://localhost:44444", cookie, ssl._create_unverified_context())) as client:
                scope = select(client, values["irc_server_name"], channel)
                # Short names exceed the count bound before the byte bound.
                names(irc, conn, "#send", [f"n{i}" for i in range(50001)])
                check(roster(client, scope)["state"] == "unavailable", "Count overflow exposed partial data")
                irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                names(irc, conn, "#send", [f"n{i:05}" + "x"*200 for i in range(18000)])
                check(roster(client, scope)["state"] == "unavailable", "Byte overflow exposed partial data")
                irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                for i in range(33000):
                    irc.send(conn, f":Absent{i}!u@h PART #send\r\n".encode())
                ping(irc, conn, "Collector", "buffer-overflow")
                check(roster(client, scope)["state"] == "unavailable", "Buffered changes exceeded their memory bound")
                names(irc, conn, "#send", [])
                irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                names(irc, conn, "#send", ["Silent"], end=False)
                time.sleep(15.2)
                check(roster(client, scope)["state"] == "unavailable", "Initial roster deadline ignored")
                names(irc, conn, "#send", ["Late"])
                check(roster(client, scope)["state"] == "unavailable", "Late terminator revived timeout")
                irc.send(conn, b":Peer!u@h PRIVMSG #send :after overflow and timeout\r\n")
                ping(irc, conn, "Collector", "still-alive")
                sent = client.send_submission(scope["server"], channel, "f"*32, "sending still works")
                check(sent["type"] == "result", sent)
                irc.wait("Collector", "PRIVMSG #send :sending still works")
    finally:
        irc.close()
    print("PASS: roster count/byte limits and 15-second timeout discard partial data without stopping history or sends")


def controls_case(executable, directory, certificates):
    from channel_actions import run as action_case
    for kind, labels in (("invite", False), ("invite", True), ("invite-no-roster", False), ("kick", False), ("kick", True), ("stale", False), ("labels", True)):
        case = directory / (kind + "-" + str(labels))
        case.mkdir(parents=True)
        action_case(executable, case, certificates, kind, labels)
