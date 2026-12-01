"""Keep split NAMES scoped to members affected by an intervening rename."""

import argparse
from contextlib import closing
from pathlib import Path
import ssl
import tempfile
import uuid

from channel_join import JoinIrc, join, joined_id
from members_wss import names, roster, select
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, web_server
from stage3_history import prepare


def rename_case(executable, directory, certs):
    from wss_client import Client

    with closing(JoinIrc()) as irc:
        values = prepare(executable, directory, irc, certs, "#send")
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            main_id = joined_id(join(cookie, csrf(cookie), "#send"))
            side_id = joined_id(join(cookie, csrf(cookie), "#qa-side"))

            def wire(*lines):
                irc.send(conn, ("\r\n".join(lines) + "\r\n").encode())
                ping(irc, conn, "Collector", uuid.uuid4().hex)

            def queries():
                with irc.changed:
                    return sum(line == "NAMES :#send" for _, line in irc.frames)

            def members(reader, scope):
                data = roster(reader, scope)
                return data, {member["nickname"]: member for member in data["members"]}

            with closing(Client("https://localhost:44444", cookie, ssl._create_unverified_context())) as main, \
                    closing(Client("https://localhost:44444", cookie, ssl._create_unverified_context())) as side:
                main_scope = select(main, values["irc_server_name"], main_id, "main")
                side_scope = select(side, values["irc_server_name"], side_id, "side")
                names(irc, conn, "#qa-side", ["@SidePerson", "SideStable"])
                _, before_side = members(side, side_scope)
                names(irc, conn, "#send", ["@MainFirst"], end=False)
                initial, _ = members(main, main_scope)
                baseline_queries = queries()
                wire(":SidePerson!qa@localhost NICK :SideRenamed")
                loading, _ = members(main, main_scope)
                check(loading == initial, ("Unrelated NICK changed a loading roster", initial, loading))
                _, after_side = members(side, side_scope)
                check("SidePerson" not in after_side and after_side["SideRenamed"]["prefix"] == "@", after_side)
                check(after_side["SideRenamed"]["member"] != before_side["SidePerson"]["member"], "Rename reused a WHOIS token")
                check(after_side["SideStable"]["member"] == before_side["SideStable"]["member"], "Unrelated token changed")
                # Role changes and a later chunk remain attributable on the main channel.
                wire(":op!qa@localhost MODE #send -o+v MainFirst MainSecond")
                names(irc, conn, "#send", ["MainSecond"])
                complete, actual = members(main, main_scope)
                check(complete["state"] == "ready" and complete["count"] == "3" and
                      set(actual) == {"Collector", "MainFirst", "MainSecond"}, complete)
                check(actual["MainFirst"].get("prefix", "") == "" and actual["MainSecond"]["prefix"] == "+", actual)
                check(queries() == baseline_queries, "Unrelated NICK caused redundant NAMES")

                # Neither endpoint may be ignored merely because it has not yet
                # appeared in a chunk. Both old-spelling and new-spelling chunks
                # must cause one conservative fresh query for a related rename.
                for index, chunk in enumerate(("@LATEOLD", "+LateNew")):
                    wire(":Collector!qa@localhost PART #send", ":Collector!qa@localhost JOIN #send")
                    names(irc, conn, "#send", ["First"], end=False)
                    before = queries()
                    unseen = roster(main, main_scope)
                    wire(":LateOld!qa@localhost NICK LateNew")
                    check(roster(main, main_scope) == unseen and queries() == before,
                          "An unseen rename invalidated names before channel evidence arrived")
                    names(irc, conn, "#send", [chunk])
                    eventually(lambda: queries() == before + 1, "Related unseen rename did not resynchronize")
                    check(roster(main, main_scope)["state"] == "loading", "Ambiguous names became ready")
                    names(irc, conn, "#send", ["First", "@LateNew"], end=False)
                    wire(":op!qa@localhost MODE #send -o+v LateNew LateNew")
                    names(irc, conn, "#send", [])
                    ready, actual = members(main, main_scope)
                    check(ready["state"] == "ready" and ready["count"] == "3" and
                          set(actual) == {"Collector", "First", "LateNew"} and actual["LateNew"]["prefix"] == "+", ready)
                    check(queries() == before + 1, "Fresh related NAMES queried repeatedly")
                    # A normal ready rename must still invalidate only its member token.
                    old_token, stable_token = actual["LateNew"]["member"], actual["First"]["member"]
                    wire(f":LateNew!qa@localhost NICK Final{index}")
                    _, renamed = members(main, main_scope)
                    check(renamed[f"Final{index}"]["member"] != old_token and
                          renamed["First"]["member"] == stable_token and renamed[f"Final{index}"]["prefix"] == "+", renamed)

                # Explicit channel events prove an identity even when neither
                # endpoint ever appears in a NAMES chunk. Test both arrival orders.
                for evidence in ("JOIN", "PART", "KICK", "MODE", "QUIT"):
                    wire(":Collector!qa@localhost PART #send", ":Collector!qa@localhost JOIN #send")
                    names(irc, conn, "#send", ["First"], end=False)
                    before = queries()
                    if evidence == "JOIN":
                        wire(":ScopedOld!qa@localhost JOIN #send", ":ScopedOld!qa@localhost NICK ScopedNew")
                    elif evidence == "PART":
                        wire(":ScopedNew!qa@localhost PART #send", ":ScopedOld!qa@localhost NICK ScopedNew")
                    elif evidence == "KICK":
                        wire(":ScopedOld!qa@localhost NICK ScopedNew", ":op!qa@localhost KICK #send ScopedOld :left")
                    elif evidence == "MODE":
                        wire(":ScopedOld!qa@localhost NICK ScopedNew", ":op!qa@localhost MODE #send +v ScopedNew")
                    else:
                        # QUIT alone is not channel evidence; a subsequent NAMES
                        # occurrence establishes that this assembly was affected.
                        wire(":ScopedOld!qa@localhost QUIT :gone", ":Different!qa@localhost NICK ScopedOld")
                        check(queries() == before and roster(main, main_scope)["state"] == "loading", "Global QUIT proved unrelated membership")
                        names(irc, conn, "#send", ["ScopedOld"], end=False)
                    names(irc, conn, "#send", [])
                    eventually(lambda: queries() == before + 1, f"{evidence} evidence did not resynchronize")
                    names(irc, conn, "#send", ["First", "ScopedNew"])
                    ready, actual = members(main, main_scope)
                    check(ready["state"] == "ready" and set(actual) == {"Collector", "First", "ScopedNew"}, (evidence, ready))
    print("PASS: unrelated NICK preserves split NAMES without a query; unseen old/new names resync, roles and WHOIS tokens reconcile")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="suda-roster-nick-") as temporary:
        root = Path(temporary)
        certificate(root, "openssl")
        directory = root / "fixture"
        directory.mkdir()
        rename_case(args.executable.resolve(), directory, root)


if __name__ == "__main__":
    main()
