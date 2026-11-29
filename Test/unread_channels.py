"""Exercise the account-wide unread list through HTTPS, IRC peers and the browser."""

import argparse
from contextlib import ExitStack, closing
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile

from channel_part import state
from channel_routing import response_json
from channel_topic import set_topic
from channel_unread import acknowledge, counts, row_id
from multiple_servers import Network, add_profile, join_dev, send_message, unread
from server_connections import checked_control
from stage1_integration import certificate, check
from stage1_send import Peer, csrf
from stage2_integration import eventually
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD


LIST = "/unread-channels"


def unread_case(executable, directory, browser_channel):
    with ExitStack() as stack:
        a, b = [stack.enter_context(closing(Network())) for _ in range(2)]
        values = prepare(executable, directory, a, directory, "#send")
        archive = Path(values["data_path"]) / "Archive.db"
        original = values["irc_server_name"]
        with web_server(executable, directory, a, values):
            cookie = login(values)
            token = csrf(cookie)
            for path in ("/channels", "/servers", "/history"):
                check(f'href="{LIST}"' in request(path=path, cookie=cookie)[2], ("Unread navigation missing", path))
            other = add_profile(cookie, token, b.port, archive)
            checked_control(cookie, token, other, "connect")
            b.wait_registered("OtherNick")
            # Exercise ID handling beyond JavaScript's precise Number range.
            with closing(sqlite3.connect(archive)) as db, db:
                db.execute("UPDATE sqlite_sequence SET seq=? WHERE name='Channel'", (2**53,))
            first = join_dev(cookie, token, original, "key-a")
            second = join_dev(cookie, token, other, "key-b")
            for channel in (first, second):
                state(cookie, channel, "Joined")
            peer_a = stack.enter_context(closing(Peer(a, "#dev")))
            peer_b = stack.enter_context(closing(Peer(b, "#dev")))
            a.echo = True
            own = send_message(cookie, token, first, "outgoing echo")
            eventually(lambda: response_json(cookie, own)["state"] == "sent", "Outgoing send did not settle")
            set_topic(peer_b, "#dev", "Topic on B")
            check(counts(cookie, LIST) == {}, "Empty list included a topic, own echo or zero-count channel")
            sign_out(cookie)
            for path in (LIST, "/unread"):
                status, _, page = request(path=path, cookie=cookie)
                check(status in (303, 401) and "#dev" not in page and "Network B" not in page, "Revoked session saw unread data")
            for text in ("first on A", "second on A"):
                peer_a.send(text)
            for text in ("first on B", "second on B", "third on B"):
                peer_b.send(text)
            cookie = login(values)
            token = csrf(cookie)
            expected = {first: "2", second: "3"}
            eventually(lambda: counts(cookie, LIST) == expected, "Offline messages were not counted separately")
            checked_control(cookie, token, other, "stop")
            check(counts(cookie, LIST) == expected, "Stopping B changed unread counts")
            before = row_id(archive, "third on B")
            status, headers, page = request(path=LIST, cookie=cookie)
            check(status == 200 and headers.get("Cache-Control") == "no-store" and "Network B" in page
                  and original in page and all(f'href="/history?channel={channel}"' in page for channel in expected),
                  "Unread page lacked labeled conversation links or allowed caching")
            check("key-a" not in page and "key-b" not in page, "Unread page exposed a channel key")
            older = f"/history?channel={second}&before={before}"
            check("first on B" in request(path=older, cookie=cookie)[2], "Earlier history unavailable on stopped server")
            saved = unread(cookie)
            check(saved[first]["read_position"] == saved[second]["read_position"] == "0", "Listing advanced a read position")
            if browser_channel:
                env = dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD)
                subprocess.run(["node", Path(__file__).with_suffix(".cjs"), browser_channel, original, first, second, before],
                               env=env, check=True, timeout=60)
            else:
                check(acknowledge(cookie, token, second, before)[0] == 200, "Could not acknowledge stopped B")
            check(counts(cookie, LIST) == {first: "2"}, "Reading B changed A or kept B on the unread list")
        with web_server(executable, directory, a, values):
            check(counts(login(values), LIST) == {first: "2"}, "Cleared row returned after restart")
    print("PASS: same-name channels, offline collection, stopped history, read isolation, revocation and restart")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-unread-channels-") as temp:
        directory = Path(temp)
        certificate(directory, "openssl")
        unread_case(args.executable.resolve(), directory, args.browser_channel)
