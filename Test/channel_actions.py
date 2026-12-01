"""Controlled channel actions using existing WSS, roster and local IRC helpers."""
from contextlib import closing
import ssl

from channel_controls_flows import Binding, invite_flow, kick_flow, role_flow, stale_scope_no_write, wrong_reply_does_not_settle, retired_label_keeps_state
from channel_controls_peer import ControlledChannelIrc
from stage1_integration import check
from stage3_auth import login, web_server
from stage3_history import prepare
from wss_client import channel_conversations, conversation_scope, Client


def run(executable, directory, certificates, kind="role", labels=False):
    with closing(ControlledChannelIrc(labels, auto_names=kind != "invite-no-roster")) as irc:
        values = prepare(executable, directory, irc, certificates, "#send")
        with web_server(executable, directory, irc, values):
            cookie = login(values)
            with closing(Client("https://localhost:44444", cookie, ssl._create_unverified_context())) as client:
                client.socket.settimeout(12)
                selected = client.command("catalog.list")["data"]["servers"][0]
                scope = dict(server=selected["key"], channel=channel_conversations(selected)[0]["id"], generation="actions")
                opened = client.command("conversation.open", **conversation_scope(scope))
                controls = opened["data"]["state"]["controls"]
                check(controls["available"] and controls["join"], controls)
                binding = Binding(scope, controls["join"])
                if kind == "role":
                    role_flow(client, binding, irc)
                elif kind in ("invite", "invite-no-roster"):
                    invite_flow(client, binding, irc)
                elif kind == "kick":
                    kick_flow(client, binding, irc)
                elif kind == "stale":
                    stale_scope_no_write(client, binding, irc)
                elif kind == "labels":
                    wrong_reply_does_not_settle(client, binding, irc)
                    retired_label_keeps_state(client, binding, irc)
                else:
                    raise AssertionError(kind)
    print("PASS: channel action", kind, "labelled" if labels else "plain")
