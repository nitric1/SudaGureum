"""Topic controls over normal authenticated WSS and a controlled loopback peer."""
from contextlib import closing
import ssl

from channel_controls_peer import ControlledChannelIrc
from channel_routing import response_json
from stage1_integration import check
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare
from wss_client import Client


def run(executable, directory, certificates, labels=False, auto_names=True):
    with closing(ControlledChannelIrc(labels, auto_names=auto_names)) as irc:
        values = prepare(executable, directory, irc, certificates, "#send")
        with web_server(executable, directory, irc, values) as connection:
            cookie = login(values)
            context = ssl._create_unverified_context()
            with closing(Client("https://localhost:44444", cookie, context)) as client:
                client.socket.settimeout(12)
                server = client.command("catalog.list")["data"]["servers"][0]
                scope = dict(server=server["key"], channel=server["channels"][0]["id"], generation="topic-controls")
                opened = client.command("conversation.open", **scope)
                controls = opened["data"]["state"]["controls"]
                check(controls["available"] and len(controls["join"]) == 32, controls)
                params = dict(scope, join=controls["join"])
                old_topic = lambda: response_json(cookie, "/updates?after=0&revision=0&channel=" + scope["channel"])["topic"]["text"]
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
                # Keep the real old token; joining again must never revive it.
                irc.send(connection, b":Collector!u@h PART #send\r\n:Collector!u@h JOIN #send\r\n")
                ping(irc, connection, "Collector", "replacement-join")
                replacement = client.command("conversation.open", **scope)["data"]["state"]["controls"]
                check(replacement["available"] and replacement["join"] != params["join"], replacement)
                before = len(irc.controls)
                result = client.command("channel.topic", **params, text="old join")
                check(result["type"] == "error" and result["error"]["code"] == "stale_scope", result)
                ping(irc, connection, "Collector", "old-token-rejected")
                check(len(irc.controls) == before, "Old join token crossed a rejoin")
    print("PASS: topic control framing, confirmation/refusal, validation and live-join token", labels, auto_names)
