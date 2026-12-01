"""Topic controls over normal authenticated WSS and a controlled loopback peer."""
from contextlib import closing
import ssl

from channel_controls_peer import ControlledChannelIrc
from channel_routing import response_json
from stage1_integration import check
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare
from wss_client import channel_conversations, conversation_scope, Client


def run(executable, directory, certificates, labels=False, auto_names=True):
    with closing(ControlledChannelIrc(labels, auto_names=auto_names)) as irc:
        values = prepare(executable, directory, irc, certificates, "#send")
        with web_server(executable, directory, irc, values) as connection:
            cookie = login(values)
            context = ssl._create_unverified_context()
            with closing(Client("https://localhost:44444", cookie, context)) as client:
                client.socket.settimeout(12)
                server = client.command("catalog.list")["data"]["servers"][0]
                scope = dict(server=server["key"], channel=channel_conversations(server)[0]["id"], generation="topic-controls")
                opened = client.command("conversation.open", **conversation_scope(scope))
                controls = opened["data"]["state"]["controls"]
                check(controls["available"] and len(controls["join"]) == 32, controls)
                params = dict(scope, join=controls["join"])
                old_topic = lambda: response_json(cookie, "/updates?after=0&revision=0&conversation=" + scope["channel"])["topic"]["text"]
                previous = old_topic()
                for text in ("two  spaces <b>& 구름", ""):
                    count = len(irc.controls)
                    client.send_request("topic-set-" + str(count), "channel.topic", params=dict(params, text=text))
                    record = irc.wait_control(count)
                    raw = record.raw.split(" ", 1)[1] if record.label else record.raw
                    check(raw == "TOPIC #send :" + text, ("Incorrect topic framing", raw))
                    check(old_topic() == previous, "Topic changed before server confirmation")
                    irc.confirm(record, batch=labels)
                    result = client.result("topic-set-" + str(count))
                    check(result["data"]["state"] == "confirmed" and result["data"]["join"] == params["join"], result)
                    eventually(lambda: old_topic() == text, "Confirmed topic missing")
                    previous = text
                for invalid in ("bad\0", "bad\r", "bad\n", "bad\x01", "구" * 180):
                    before = len(irc.controls)
                    result = client.command("channel.topic", **params, text=invalid)
                    check(result["type"] == "error" or result.get("data", {}).get("state") == "refused", result)
                    ping(irc, connection, "Collector", "invalid-topic")
                    check(len(irc.controls) == before, "Invalid topic reached IRC")
                count = len(irc.controls)
                client.send_request("refused-topic", "channel.topic", params=dict(params, text="refused"))
                record = irc.wait_control(count)
                irc.refuse(record, batch=labels)
                check(client.result("refused-topic")["data"]["state"] == "refused", "Topic refusal not attributed")
                check(old_topic() == previous, "Refusal changed the topic")
                before = len(irc.controls)
                result = client.command("channel.topic", **params, text=previous)
                check(result["data"]["state"] == "unchanged" and len(irc.controls) == before, "Current topic was not a local no-op")
                irc.send(connection, b":local 005 Collector TOPICLEN=4 :supported\r\n")
                ping(irc, connection, "Collector", "topic-limit")
                result = client.command("channel.topic", **params, text="12345")
                check(result["data"]["state"] == "refused" and "4" in result["data"]["detail"], result)
                check(len(irc.controls) == before, "Oversized advertised topic reached IRC")
                irc.send(connection, b":local 005 Collector -TOPICLEN :supported\r\n")
                ping(irc, connection, "Collector", "topic-limit-removed")
                for size in (433, 497, 498):
                    ident = "topic-boundary-" + str(size)
                    client.send_request(ident, "channel.topic", params=dict(params, text="x" * size))
                    if size <= 497:
                        record = irc.wait_control(before)
                        raw = record.raw.split(" ", 1)[1] if record.label else record.raw
                        check(len((raw + "\r\n").encode()) == size + 15, "Incorrect command byte boundary")
                        if size == 433:
                            irc.confirm(record, batch=labels)
                        else:
                            # The longest client frame leaves no room for a server
                            # prefix. Prove dispatch with a valid scoped refusal,
                            # rather than emitting an over-limit tagged echo.
                            irc.refuse(record, batch=labels)
                        result = client.result(ident)
                        check(result["data"]["state"] == ("confirmed" if size == 433 else "refused"), result)
                        before += 1
                    else:
                        check(client.result(ident)["data"]["state"] == "refused" and len(irc.controls) == before,
                              "Over-limit command reached IRC")
                # Keep the real old token; joining again must never revive it.
                irc.send(connection, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                ping(irc, connection, "Collector", "replacement-join")
                replacement = client.command("conversation.open", **conversation_scope(scope))["data"]["state"]["controls"]
                check(replacement["available"] and replacement["join"] != params["join"], replacement)
                before = len(irc.controls)
                result = client.command("channel.topic", **params, text="old join")
                check(result["type"] == "error" and result["error"]["code"] == "stale_scope", result)
                ping(irc, connection, "Collector", "old-token-rejected")
                check(len(irc.controls) == before, "Old join token crossed a rejoin")
    print("PASS: topic control framing, confirmation/refusal, validation and live-join token", labels, auto_names)


def chat_isolation_case(executable, directory, certificates):
    from submission_wss import settled
    for scenario in ("plain-482", "labelled-442", "retired-442"):
        case = directory / scenario
        case.mkdir()
        labels = scenario == "labelled-442"
        with closing(ControlledChannelIrc(labels=labels, echo=False)) as irc:
            irc.hold_ping = True
            values = prepare(executable, case, irc, certificates, "#send")
            with web_server(executable, case, irc, values) as connection:
                cookie = login(values)
                context = ssl._create_unverified_context()
                with closing(Client("https://localhost:44444", cookie, context)) as topic, closing(Client("https://localhost:44444", cookie, context)) as chat:
                    topic.socket.settimeout(12); chat.socket.settimeout(12)
                    selected = topic.command("catalog.list")["data"]["servers"][0]
                    scope = dict(server=selected["key"], channel=channel_conversations(selected)[0]["id"], generation="topic-tab")
                    controls = topic.command("conversation.open", **conversation_scope(scope))["data"]["state"]["controls"]
                    chat.command("conversation.open", **conversation_scope(dict(scope, generation="chat-tab")))
                    topic.send_request("held-topic", "channel.topic", params=dict(scope, join=controls["join"], text="held topic"))
                    record = irc.wait_control(0)
                    identifier = "c" * 32
                    chat.send_submission(scope["server"], scope["channel"], identifier, "chat outcome evidence")
                    if not labels:
                        ping(irc, connection, "Collector", "queued-chat")
                        check(not any(item.command == "PRIVMSG" for item in irc.commands), "Plain chat crossed an unresolved channel control")
                    if scenario == "plain-482":
                        irc.reply(record, [":local 482 Collector #send :Topic privilege refusal"])
                        check(topic.result("held-topic")["data"]["state"] == "refused", "482 was withheld from its unique control")
                    elif scenario == "retired-442":
                        check(topic.result("held-topic")["data"]["state"] == "unconfirmed", "Silent control did not retire")
                    eventually(lambda: any(item.command == "PING" for item in irc.commands), "Chat feedback barrier absent")
                    if scenario != "plain-482":
                        irc.reply(record, [":local 442 Collector #send :Shared absence refusal"], label="")
                    ping(irc, connection, "Collector", "interleaved-feedback")
                    value = chat.get_submission(scope["server"], scope["channel"], identifier)
                    if scenario == "plain-482":
                        check(value["data"]["state"] not in ("failed", "unknown"), ("Control 482 corrupted chat", value))
                    else:
                        check(value["data"]["state"] == "unknown", ("Shared 442 fabricated a definite chat outcome", value))
                    barrier = next(item for item in reversed(irc.commands) if item.command == "PING")
                    irc.send(connection, f":local PONG local :{barrier.params[-1]}\r\n".encode())
                    settled(chat, scope["server"], scope["channel"], identifier, "sent" if scenario == "plain-482" else "unknown")
                    if labels:
                        irc.confirm(record, batch=True)
                        check(topic.result("held-topic")["data"]["state"] == "confirmed", "Labeled topic evidence was lost")
        print("PASS: two-socket control/chat serialization and evidence", scenario)
