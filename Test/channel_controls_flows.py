"""Shared assertions for authenticated channel controls and real IRC evidence."""
from dataclasses import dataclass
import time
from uuid import uuid4

from channel_controls_peer import parse_wire
from channel_routing import response_json
from wss_client import conversation_scope
from members_wss import roster
from stage1_integration import check
from stage2_integration import eventually, ping

JOIN_FIELD = "join"


def join_from_open(opened):
    controls = opened["data"]["state"]["controls"]
    check(controls["available"] and controls["join"], controls)
    return controls["join"]


@dataclass(frozen=True)
class Binding:
    scope: dict
    join: str

    def channel(self, **arguments):
        return dict(self.scope, **{JOIN_FIELD: self.join}, **arguments)

    def member(self, client, nickname, **arguments):
        snapshot = roster(client, self.scope)
        check(snapshot["state"] == "ready", snapshot)
        selected = next(item for item in snapshot["members"] if item["nickname"] == nickname)
        return self.channel(membership=snapshot["membership"], member=selected["member"], **arguments)


def pending(client, irc, operation, params, exact_wire):
    ident = "s2-" + uuid4().hex
    with irc.changed:
        index = len(irc.controls)
    client.send_request(ident, operation, params=params)
    native = irc.wait_control(index)
    _, separator, without_tags = native.raw.partition(" ")
    untagged = without_tags if native.raw.startswith("@") else native.raw
    check(untagged == exact_wire, ("Wrong exact frame", native.raw, exact_wire))
    check(len((untagged + "\r\n").encode("utf-8")) <= 512, "Encoded control exceeded IRC limit")
    check(bool(native.label) == irc.labels, "Wrong label negotiation/control framing")
    return ident, native


def outcome(client, ident, expected):
    response = client.result(ident)
    check(response["type"] == "result" and response["data"]["state"] == expected, response)
    return response


def no_terminal(client, ident):
    # Send an unrelated read after an IRC ping barrier. Store any interleaved
    # mutation reply rather than timing out a buffered socket makefile.
    check(client.command("catalog.list")["type"] == "result", "Read fence failed")
    check(ident not in client.results, ("Premature control settlement", client.results.get(ident)))


def topic_text(cookie, channel):
    return response_json(cookie, "/updates?after=0&revision=0&conversation=" + channel)["topic"]["text"]


def wait_topic_event(client, expected, scope, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        event = client.events.pop(0) if client.events else client.receive()
        if event.get("type") in ("result", "error"):
            client.results[event["id"]] = event
            continue
        data = event.get("data", {})
        if event.get("event") == "conversation.batch" and all(data.get(k) == v for k, v in conversation_scope(scope).items()):
            if data["state"]["topic"]["text"] == expected:
                return
    raise AssertionError(("Missing authoritative topic event", expected))


def topic_flow(client, watcher, binding, irc, cookie):
    channel = binding.scope["channel"]
    previous = topic_text(cookie, channel)
    for text in ("two  spaces <b>& 구름", ""):
        ident, native = pending(client, irc, "channel.topic",
                                binding.channel(text=text), "TOPIC #send :" + text)
        check(topic_text(cookie, channel) == previous, "Topic changed before server evidence")
        no_terminal(client, ident)
        irc.confirm(native, batch=irc.labels)
        outcome(client, ident, "confirmed")
        eventually(lambda: topic_text(cookie, channel) == text, "Topic event did not update display data")
        # The watcher must have opened the identical scope with its own generation.
        watcher_scope = dict(binding.scope, generation="s2-watcher")
        wait_topic_event(watcher, text, watcher_scope)
        previous = text
    ident, native = pending(client, irc, "channel.topic",
                            binding.channel(text="refused draft"), "TOPIC #send :refused draft")
    irc.refuse(native)
    outcome(client, ident, "refused")
    check(topic_text(cookie, channel) == previous, "Refusal changed topic")


def role_flow(client, binding, irc):
    # Seed @+Peer so removing op proves fallback rather than clearing all roles.
    for mode, prefix in (("-o", "+"), ("+o", "@"), ("-v", "@"), ("-o", ""), ("+v", "+")):
        before = roster(client, binding.scope)
        member = next(item for item in before["members"] if item["nickname"] == "Peer")
        ident, native = pending(client, irc, "channel.role",
                                binding.member(client, "Peer", mode=mode), f"MODE #send {mode} Peer")
        no_terminal(client, ident)
        irc.confirm(native, batch=irc.labels)
        outcome(client, ident, "confirmed")
        after = roster(client, binding.scope)
        current = next(item for item in after["members"] if item["nickname"] == "Peer")
        check(current.get("prefix", "") == prefix, (mode, current))
        check(current["member"] == member["member"] and before["count"] == after["count"],
              "Role-only event replaced identity or count")


    before = roster(client, binding.scope)
    count = len(irc.controls)
    invalid = client.command("channel.role", **binding.member(client, "Peer", mode="+ov"))
    check(invalid["type"] == "error" and invalid["error"]["code"] == "invalid_content", invalid)
    check(len(irc.controls) == count, "Multi-mode request reached IRC")
    ident, native = pending(client, irc, "channel.role",
                            binding.member(client, "Peer", mode="+o"), "MODE #send +o Peer")
    irc.refuse(native, batch=irc.labels)
    outcome(client, ident, "refused")
    check(roster(client, binding.scope)["members"] == before["members"], "Refusal fabricated a role change")


    # Known +o is a no-op; a later -o/+o pair must still reach the server.
    ident, native = pending(client, irc, "channel.role", binding.member(client, "Peer", mode="+o"), "MODE #send +o Peer")
    irc.confirm(native, batch=irc.labels); outcome(client, ident, "confirmed")
    count = len(irc.controls)
    result = client.command("channel.role", **binding.member(client, "Peer", mode="+o"))
    check(result["data"]["state"] == "unchanged" and len(irc.controls) == count, "Known role no-op wrote or retired a request")
    for mode in ("-o", "+o"):
        ident, native = pending(client, irc, "channel.role", binding.member(client, "Peer", mode=mode), f"MODE #send {mode} Peer")
        irc.confirm(native, batch=irc.labels); outcome(client, ident, "confirmed")
    before = roster(client, binding.scope)["members"]
    ident, native = pending(client, irc, "channel.role", binding.member(client, "Peer", mode="-o"), "MODE #send -o Peer")
    irc.reply(native, [":local 441 Collector Peer #other :Wrong channel"])
    no_terminal(client, ident)
    irc.reply(native, [":local 441 Collector Peer #send :No longer in channel"], batch=irc.labels)
    outcome(client, ident, "refused")
    check(roster(client, binding.scope)["members"] == before, "441 fabricated a role or membership change")
    ident, native = pending(client, irc, "channel.role", binding.member(client, "Peer", mode="-o"), "MODE #send -o Peer")
    irc.send(native.connection, b":Peer!u@h PART #send\r\n")
    irc.reply(native, [":local 441 Collector Peer #send :Already departed"], batch=irc.labels)
    outcome(client, ident, "refused")
    check(not any(m["nickname"] == "Peer" for m in roster(client, binding.scope)["members"]), "Real PART was lost")


def invite_flow(client, binding, irc):
    before_count = len(irc.controls)
    for nickname in ("", "A,B", "A B", "A*", "#other", "bad\r\n", "v" * 510):
        result = client.command("channel.invite", **binding.channel(nickname=nickname))
        check(result["type"] == "error" and result["error"]["code"] == "invalid_content", result)
    check(len(irc.controls) == before_count, "Invalid invite target reached IRC")
    before = roster(client, binding.scope)
    for nickname, accepted in (("Visitor", True), ("Denied", False)):
        ident, native = pending(client, irc, "channel.invite",
                                binding.channel(nickname=nickname), f"INVITE {nickname} #send")
        no_terminal(client, ident)
        if accepted:
            irc.confirm(native, batch=irc.labels)
        else:
            irc.refuse(native, "401", target=nickname, batch=irc.labels)
        outcome(client, ident, "confirmed" if accepted else "refused")
        after = roster(client, binding.scope)
        check(after["members"] == before["members"], "Invite fabricated membership")


def kick_flow(client, binding, irc):
    for reason in ("bad\r\n", "bad\x00", "bad\x01", "x" * 510):
        before = len(irc.controls)
        result = client.command("channel.kick", **binding.member(client, "Peer", reason=reason))
        check(result["type"] == "error" or result.get("data", {}).get("state") == "refused", result)
        check(len(irc.controls) == before, "Invalid kick reason wrote IRC")
    for numeric in ("482", "441"):
        ident, native = pending(client, irc, "channel.kick", binding.member(client, "Peer"), "KICK #send Peer")
        irc.reply(native, [":local " + numeric + " Collector " + ("Peer #send" if numeric == "441" else "#send") + " :Denied"], batch=irc.labels)
        outcome(client, ident, "refused")
        check(any(m["nickname"] == "Peer" for m in roster(client, binding.scope)["members"]), "Refusal removed target")
    for nickname, reason in (("Peer", None), ("Alpha", "two  spaces 구름"), ("Collector", "self kick")):
        params = binding.member(client, nickname, **({} if reason is None else {"reason": reason}))
        wire = "KICK #send " + nickname + ("" if reason is None else " :" + reason)
        ident, native = pending(client, irc, "channel.kick", params, wire)
        check(any(m["nickname"] == nickname for m in roster(client, binding.scope)["members"]),
              "Kick removed target before server evidence")
        no_terminal(client, ident)
        irc.reply(native, [f":Collector!test@localhost KICK #other {nickname} :Wrong channel"])
        no_terminal(client, ident)
        irc.confirm(native, batch=irc.labels)
        outcome(client, ident, "confirmed")  # Must survive removal of its dispatch member token.
        check(not any(m["nickname"] == nickname for m in roster(client, binding.scope)["members"]),
              "Confirmed KICK did not remove target")


def stale_scope_no_write(client, binding, irc):
    # Run before any valid control, so a busy-slot error cannot mask stale validation.
    stale = binding.channel(text="must not dispatch")
    stale[JOIN_FIELD] = "retired-join-token"
    before = len(irc.controls)
    result = client.command("channel.topic", **stale)
    check(result["type"] == "error", result)
    ping(irc, irc.connections[0], "Collector", "stale-join-fence")
    check(len(irc.controls) == before, "Old join token wrote a control")
    # Retain real member and join identities across rename/reuse and self rejoin.
    selected = binding.member(client, "Peer", mode="+o")
    conn = irc.connections[0]
    irc.send(conn, b":Peer!u@h NICK Renamed\r\n:Peer!new@h JOIN #send\r\n")
    ping(irc, conn, "Collector", "reused-row-fence")
    before = len(irc.controls)
    result = client.command("channel.role", **selected)
    check(result["type"] == "error", result)
    ping(irc, conn, "Collector", "stale-member-fence")
    check(len(irc.controls) == before, "Renamed/reused member token wrote a control")
    del selected["mode"]
    result = client.command("channel.kick", **selected)
    check(result["type"] == "error", result)
    old_join = binding.channel(nickname="Visitor")
    irc.send(conn, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
    ping(irc, conn, "Collector", "rejoin-fence")
    result = client.command("channel.invite", **old_join)
    check(result["type"] == "error", result)
    ping(irc, conn, "Collector", "stale-kick-fence")
    check(len(irc.controls) == before, "Stale member or previous join wrote a control")


def retired_label_keeps_state(client, binding, irc):
    check(irc.labels, "This flow requires labelled IRC")
    ident, native = pending(client, irc, "channel.role",
                            binding.member(client, "Peer", mode="-o"), "MODE #send -o Peer")
    irc.reply(native, [":Collector!test@localhost MODE #send -v Peer"], label="control-retired")
    ping(irc, native.connection, "Collector", "retired-event-fence")
    no_terminal(client, ident)
    current = next(m for m in roster(client, binding.scope)["members"] if m["nickname"] == "Peer")
    check(current.get("prefix") == "@", "Retired label swallowed authoritative MODE")
    irc.confirm(native)
    outcome(client, ident, "confirmed")


def wrong_reply_does_not_settle(client, binding, irc):
    ident, native = pending(client, irc, "channel.invite",
                            binding.channel(nickname="Visitor"), "INVITE Visitor #send")
    # An exact label is insufficient without the correct recipient AND arguments.
    irc.reply(native, [":local 341 OtherAccount Visitor #send",
                       ":local 341 Collector Different #send",
                       ":local 341 Collector Visitor #other"])
    ping(irc, native.connection, "Collector", "wrong-evidence-fence")
    no_terminal(client, ident)
    irc.confirm(native, batch=irc.labels)
    outcome(client, ident, "confirmed")

