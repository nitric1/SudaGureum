"""Verify mixed IRC modes and live role prefixes through the normal WSS roster."""

import argparse
from contextlib import closing
from pathlib import Path
import socket
import ssl
import tempfile
import uuid

from stage1_integration import check
from stage2_integration import eventually, ping, rows
from stage2_outcomes import FeedbackIrc
from stage3_auth import certificate, login, web_server
from wss_client import channel_conversations, conversation_scope, Client
from stage5_collection import RecoveryIrc, application, prepare, receive, wait_state


def mode_case(executable, directory, certificates):
    irc = RecoveryIrc()
    values = prepare(executable, directory, irc, certificates)
    channel = values["irc_channel"]
    try:
        with application(executable, directory, values):
            irc.wait("Collector", f"JOIN :{channel}")
            wait_state(values, 1, 0)
            conn = irc.connections[-1]
            commands = [
                ":local 005 Collector CHANMODES=beI,k,flj,imnt PREFIX=(Yov)!@+ :supported",
                f":local 353 Collector = {channel} :!Founder @+Collector +Voice",
                f":Operator!test@localhost MODE {channel} -f",
                f":Operator!test@localhost MODE {channel} -f+o Collector",
                f":Operator!test@localhost MODE {channel} +beIklov *!*@ban *!*@except *!*@invite secret 12 Collector Voice",
                f":Operator!test@localhost MODE {channel} -bIe-k+l *!*@ban *!*@invite *!*@except secret 8",
                f":Operator!test@localhost MODE {channel} +Y-o Founder Collector",
                f":Operator!test@localhost MODE {channel} -j+f 5",
                # Tolerate incomplete mode notifications without losing the connection.
                f":Operator!test@localhost MODE {channel} +o",
                f":Operator!test@localhost MODE {channel}",
            ]
            for index, command in enumerate(commands):
                irc.send(conn, (command + "\r\n").encode())
                ping(irc, conn, "Collector", f"mode-{index}")
            receive(irc, conn, values, "after-modes")
            check([record[7] for record in rows(Path(values["data_path"]) / "Archive.db")] == ["after-modes"],
                  "Channel mode processing stopped collection")
            check(len(irc.connections) == 1, "Channel mode processing disconnected IRC")
    finally:
        irc.close()
    print("PASS: type C removal, mixed argument modes, unknown/multiple PREFIX and incomplete MODE keep IRC collecting")



class RoleIrc(FeedbackIrc):
    def __init__(self, capabilities, reject_multi=False):
        self.reject_multi = reject_multi
        self.capabilities = capabilities
        super().__init__(labels=True)

    def send(self, conn, data):
        if data.startswith(b":local CAP * LS"):
            data = (":local CAP * LS * :multi-prefix\r\n:local CAP * LS :" +
                    self.capabilities.replace("multi-prefix", "") + "\r\n").encode()
            if "multi-prefix" not in self.capabilities:
                data = f":local CAP * LS :{self.capabilities}\r\n".encode()
        if data.startswith(b":local CAP * ACK :") and b"multi-prefix" in data:
            # Reject a combined request even when every capability was advertised.
            if self.reject_multi or b"batch" in data or b"labeled-response" in data:
                data = data.replace(b" ACK :", b" NAK :", 1)
        super().send(conn, data)


def roster(client, scope):
    result = client.command("members.open", **scope)
    check(result["type"] == "result", result)
    data = result["data"]
    check(data["cursor"] is None, "Small role fixture unexpectedly paged")
    return data, {member["nickname"]: member.get("prefix", "") for member in data["members"]}


def role_case(executable, directory, certificates):
    with closing(RoleIrc("batch labeled-response multi-prefix")) as irc:
        values = prepare(executable, directory, irc, certificates)
        channel = values["irc_channel"]
        with web_server(executable, directory, irc, values) as conn:
            eventually(lambda: [line for _, line in irc.frames if line.startswith("CAP REQ ")] ==
                       ["CAP REQ :batch labeled-response", "CAP REQ :multi-prefix"],
                       "multi-prefix was not negotiated independently")
            irc.send(conn, (":local 005 Collector CHANMODES=beI,k,flj,imnt PREFIX=(voY)+@! :supported\r\n"
                            f":local 366 Collector {channel} :Drain\r\n").encode())
            irc.wait("Collector", f"NAMES :{channel}")
            irc.send(conn, (
                f":local 353 Collector = {channel} :@+Collector !Founder Plain +Future +Gone\r\n"
                f":Founder!p@local JOIN {channel}\r\n"
                f":Oper!p@local MODE {channel} +Y-v Later Collector\r\n"
                f":Oper!p@local MODE {channel} +Y-v Future Future\r\n"
                f":Gone!p@local PART {channel}\r\n"
                f":local 353 Collector = {channel} :@Founder !Later +Future +Gone\r\n"
                f":local 366 Collector {channel} :End\r\n").encode())
            ping(irc, conn, "Collector", "role-names-ready")
            with closing(Client("https://127.0.0.1:44444", login(values), ssl._create_unverified_context())) as client:
                server = client.command("catalog.list")["data"]["servers"][0]
                scope = dict(server=server["key"], channel=channel_conversations(server)[0]["id"], generation="roles")
                opened = client.command("conversation.open", **conversation_scope(scope))
                check(opened["type"] == "result", opened)
                data, members = roster(client, scope)
                expected = dict(Collector="@", Founder="@", Plain="", Future="!", Later="!")
                check(data["state"] == "ready" and data["count"] == "5" and members == expected,
                      ("Advertised order, merged NAMES or intervening MODE/rename/departure lost", data))
                # Rename the synchronized identity without exposing an intermediate count.
                irc.send(conn, b":Future!p@local NICK :Renamed\r\n")
                ping(irc, conn, "Collector", "role-rename")
                expected["Renamed"] = expected.pop("Future")
                data, members = roster(client, scope)
                check(data["count"] == "5" and members == expected, ("Rename lost roles", data))
                membership, names = data["membership"], set(members)

                def apply(command, changes, changed=True):
                    nonlocal data, members
                    client.events.clear()
                    irc.send(conn, (command + "\r\n").encode())
                    ping(irc, conn, "Collector", "roles-" + str(data["revision"]))
                    if changed:
                        for _ in range(100):
                            message = client.events.pop(0) if client.events else client.receive()
                            if message.get("event") == "members.changed":
                                check(all(message["data"][key] == value for key, value in scope.items()), message)
                                break
                        else:
                            raise AssertionError("Role-only update did not wake the roster subscription")
                    previous_revision = data["revision"]
                    data, members = roster(client, scope)
                    expected.update(changes)
                    check(data["count"] == "5" and data["membership"] == membership and
                          set(members) == names and members == expected, ("Role update changed identity/count", data))
                    if changed:
                        check(int(data["revision"]) > int(previous_revision), "Role change did not advance the snapshot")
                        if " MODE " in command:
                            check(int(data["revision"]) == int(previous_revision) + 1,
                                  "A single MODE published intermediate role states")

                apply(f":Oper!p@local MODE {channel} +beIklv-Y *!*@ban *!*@except *!*@invite key 12 Founder Founder",
                      dict(Founder="+"))
                # Removing a type-C mode must not consume the role target.
                apply(f":Oper!p@local MODE {channel} -f-v Founder", dict(Founder="@"))
                apply(f":Oper!p@local MODE {channel} -o Founder", dict(Founder=""))
                apply(f":Oper!p@local MODE {channel} +Y Founder", dict(Founder="!"))
                apply(f":Oper!p@local MODE {channel} +o-v Collector Renamed", dict(Collector="@"), changed=False)
                # Bad advertisements are atomic: no duplicate modes/symbols or partial mappings.
                for bad in ("(voY)+@", "(vv)@+", "(vo)@@", "(v1)+!", "(vo)+:", "(o)A", "(o)1", "(o)["):
                    irc.send(conn, f":local 005 Collector PREFIX={bad} :supported\r\n".encode())
                    ping(irc, conn, "Collector", "invalid-" + bad)
                    current, actual = roster(client, scope)
                    check(actual == expected and current["count"] == "5", ("Invalid PREFIX changed roles", current))
                apply(":local 005 Collector PREFIX=(Yov)!@+ :supported", dict(Collector="@", Founder="!", Later="!", Renamed="!"))
                apply(":local 005 Collector PREFIX=() :supported", {name: "" for name in names})
                # Default o/v must remain disabled after an explicit empty PREFIX.
                apply(f":Oper!p@local MODE {channel} +ov Founder Collector", {}, changed=False)
                apply(":local 005 Collector -PREFIX :supported", {}, changed=True)
                apply(f":Oper!p@local MODE {channel} +vo Founder Founder", dict(Founder="@"))
                apply(f":Oper!p@local MODE {channel} -o Founder", dict(Founder="+"))
                apply(f":Oper!p@local MODE {channel} -v Founder", dict(Founder=""))
                # Raw NAMES remains omitted from diagnostics.
                receive(irc, conn, values, "after-role-changes")
                check([record[7] for record in rows(Path(values["data_path"]) / "Archive.db")] == ["after-role-changes"],
                      "Role processing interrupted history collection")
    print("PASS: arbitrary/reordered PREFIX, NAMES merge, wire-order MODE, fallback, empty/invalid PREFIX and stable roster identity/count")


def capability_case(executable, directory, certificates, capabilities, requested, reject_multi=False):
    with closing(RoleIrc(capabilities, reject_multi=reject_multi)) as irc:
        values = prepare(executable, directory, irc, certificates)
        channel = values["irc_channel"]
        collector = "@+Collector" if "multi-prefix" in capabilities and not reject_multi else "@Collector"
        with web_server(executable, directory, irc, values) as conn:
            eventually(lambda: any(line == "CAP :END" for _, line in irc.frames), "CAP negotiation did not finish")
            requests = [line for _, line in irc.frames if line.startswith("CAP REQ ")]
            check(requests == ["CAP REQ :" + value for value in requested], (capabilities, requests))
            irc.send(conn, (
                ":local 005 Collector PREFIX=(o)A :supported\r\n"
                f":local 353 Collector = {channel} :{collector} +Voice Plain Alice\r\n"
                f":local 366 Collector {channel} :End\r\n").encode())
            ping(irc, conn, "Collector", "default-prefixes")
            with closing(Client("https://127.0.0.1:44444", login(values), ssl._create_unverified_context())) as client:
                server = client.command("catalog.list")["data"]["servers"][0]
                scope = dict(server=server["key"], channel=channel_conversations(server)[0]["id"], generation="defaults")
                check(client.command("conversation.open", **conversation_scope(scope))["type"] == "result", "Conversation open failed")
                data, members = roster(client, scope)
                check(data["count"] == "4" and members == dict(Collector="@", Voice="+", Plain="", Alice=""), data)
                irc.auto_pong = True
                identifier = uuid.uuid4().hex
                sent = client.send_submission(scope["server"], scope["channel"], identifier, "CAP role send")
                check(sent["type"] == "result", sent)
                eventually(lambda: irc.labels_seen, "CAP fixture did not receive the WSS send")
                label = irc.labels_seen[-1]
                check(bool(label) == ("batch labeled-response" in requested), "multi-prefix reply changed send labels")
                if label:
                    irc.send(conn, (f"@label={label} :local BATCH +role-send labeled-response\r\n"
                                    "@batch=role-send :local ACK\r\n:local BATCH -role-send\r\n").encode())
                eventually(lambda: client.get_submission(scope["server"], scope["channel"], identifier).get("data", {}).get("state") == "sent",
                           "CAP send did not settle through its existing response path")

                irc.send(conn, f":Oper!p@local MODE {channel} -o Collector\r\n".encode())
                ping(irc, conn, "Collector", "default-fallback")
                data, members = roster(client, scope)
                check(data["count"] == "4" and members["Collector"] == ("+" if collector.startswith("@+") else ""), data)
                irc.send(conn, (":local 005 Collector PREFIX=(Y)! :supported\r\n"
                                f":Oper!p@local MODE {channel} +Y Collector\r\n").encode())
                ping(irc, conn, "Collector", "custom-before-reconnect")
                check(roster(client, scope)[1]["Collector"] == "!", "Custom role was not applied")
                # Reconnect this same client without a new PREFIX advertisement.
                conn.shutdown(socket.SHUT_RDWR)
                eventually(lambda: len(irc.connections) == 2 and
                           sum(line == f"JOIN :{channel}" for _, line in irc.frames) == 2,
                           "Collector did not reconnect", timeout=15)
                conn = irc.connections[-1]
                irc.send(conn, (f":local 353 Collector = {channel} :{collector} +Voice Plain Alice\r\n"
                                f":local 366 Collector {channel} :End\r\n").encode())
                ping(irc, conn, "Collector", "default-after-reconnect")
                data, members = roster(client, scope)
                check(data["count"] == "4" and members == dict(Collector="@", Voice="+", Plain="", Alice=""),
                      ("PREFIX roles leaked across IRC attempts", data))
    print(f"PASS: default PREFIX and independent capability selection ({capabilities or 'none'})")



def prefix_resync_case(executable, directory, certificates):
    with closing(RoleIrc("")) as irc:
        values = prepare(executable, directory, irc, certificates)
        channel = values["irc_channel"]
        with web_server(executable, directory, irc, values) as conn:
            def wire(*lines):
                irc.send(conn, ("\r\n".join(lines) + "\r\n").encode())
                ping(irc, conn, "Collector", uuid.uuid4().hex)

            def queries():
                return sum(line == f"NAMES :{channel}" for _, line in irc.frames)

            with closing(Client("https://127.0.0.1:44444", login(values), ssl._create_unverified_context())) as client:
                server = client.command("catalog.list")["data"]["servers"][0]
                scope = dict(server=server["key"], channel=channel_conversations(server)[0]["id"], generation="prefix-resync")
                check(client.command("conversation.open", **conversation_scope(scope))["type"] == "result", scope)
                # Only the rank changes: existing parsed modes remain attributable.
                wire(f":local 353 Collector = {channel} :@+Rank",
                     ":local 005 Collector PREFIX=(vohqa)+@%~& :supported",
                     f":local 353 Collector = {channel} :@Also",
                     f":local 366 Collector {channel} :End")
                data, members = roster(client, scope)
                check(data["state"] == "ready" and data["count"] == "3" and
                      members == dict(Collector="", Rank="+", Also="@") and queries() == 0, data)

                wire(f":Collector!p@local PART {channel}", f":Collector!p@local JOIN {channel}",
                     f":local 353 Collector = {channel} :@+Old",
                     ":local 005 Collector PREFIX=(Yo)!@ :supported")
                data, _ = roster(client, scope)
                membership = data["membership"]
                check(data["state"] == "unavailable" and data["count"] is None, data)
                # These rows still belong to the old interpretation and cannot leak as nicks.
                wire(f":local 353 Collector = {channel} :+Stale !Wrong @Old",
                     f":local 366 Collector {channel} :Drain")
                eventually(lambda: queries() == 1, "PREFIX remap did not query after draining")
                data, _ = roster(client, scope)
                check(data["state"] == "loading" and data["membership"] == membership, data)
                wire(f":local 353 Collector = {channel} :!New @Rank",
                     f":local 366 Collector {channel} :End")
                data, members = roster(client, scope)
                check(data["state"] == "ready" and data["count"] == "3" and
                      members == dict(Collector="", New="!", Rank="@") and data["membership"] == membership, data)

                # A departed nick rejoining during assembly may be a different identity.
                wire(f":Collector!p@local PART {channel}", f":Collector!p@local JOIN {channel}",
                     f":local 353 Collector = {channel} :!Reuse",
                     f":Reuse!p@local PART {channel}", f":Reuse!other@local JOIN {channel}",
                     f":local 353 Collector = {channel} :!Reuse")
                data, _ = roster(client, scope)
                check(data["state"] == "unavailable" and data["count"] is None, data)
                wire(f":local 366 Collector {channel} :Drain")
                eventually(lambda: queries() == 2, "Reused JOIN identity did not request fresh NAMES")
                wire(f":local 353 Collector = {channel} :@Reuse",
                     f":local 366 Collector {channel} :End")
                data, members = roster(client, scope)
                check(data["count"] == "2" and members == dict(Collector="", Reuse="@"), data)
    print("PASS: rank-only PREFIX preserves assembly, remapping drains old chunks and reused JOIN identities resynchronize")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-modes-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        executable = args.executable.resolve()
        mode_case(executable, root, root)
        roles = root / "roles"
        roles.mkdir()
        role_case(executable, roles, root)
        for index, (offered, requested) in enumerate((
                ("multi-prefix", ["multi-prefix"]),
                ("multi-prefix labeled-response", ["multi-prefix"]),
                ("batch labeled-response", ["batch labeled-response"]),
                ("batch labeled-response multi-prefix", ["batch labeled-response", "multi-prefix"]),
                ("", []))):
            directory = root / f"caps-{index}"
            directory.mkdir()
            capability_case(executable, directory, root, offered, requested)
        directory = root / "cap-rejection"
        directory.mkdir()
        capability_case(executable, directory, root, "batch labeled-response multi-prefix",
                        ["batch labeled-response", "multi-prefix"], reject_multi=True)
        directory = root / "resync"
        directory.mkdir()
        prefix_resync_case(executable, directory, root)
        from channel_actions import run as action_case
        for labels in (False, True):
            directory = root / ("outgoing-roles-" + str(labels))
            directory.mkdir()
            action_case(executable, directory, root, "role", labels)


if __name__ == "__main__":
    main()
