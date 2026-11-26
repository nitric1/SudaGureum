"""Exercise the configured IRC profile through the signed-in web interface and IRC."""

import argparse
from contextlib import closing
from html import escape
from pathlib import Path
import sqlite3
import ssl
import tempfile

from channel_list import channel_rows
from channel_part import PartIrc, part, state
from stage1_integration import certificate, check
from stage1_send import csrf
from stage2_integration import eventually, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage5_collection import application
from stage5_reconnect import wait_https


def check_server_list(cookie, name):
    status, headers, body = request(path="/servers", cookie=cookie)
    check(status == 200 and headers.get("Cache-Control") == "no-store", (status, headers))
    check(escape(name) in body, "Saved server missing from the server list")


def configured_profile(executable, directory):
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(directory / "cert.pem", directory / "key.pem")
    irc = PartIrc()
    irc.context = tls
    other = PartIrc()
    try:
        values = prepare(executable, directory, irc, directory, "#send")
        name, nickname, channel = "Home <IRC>", values["irc_nickname"], values["irc_channel"]
        values.update(irc_server_name=name, irc_tls="true", irc_ca_file=str(directory / "cert.pem"),
                      irc_connect_timeout_sec="7")
        archive = Path(values["data_path"]) / "Archive.db"
        with web_server(executable, directory, irc, values) as conn:
            cookie = login(values)
            check('href="/servers"' in request(path="/", cookie=cookie)[2], "No navigation to servers")
            check_server_list(cookie, name)
            record, = channel_rows(archive, values)
            check(irc.targets("JOIN") == [channel], irc.frames)
            check(part(cookie, csrf(cookie), record[0])[0] == 303, "Could not leave the seed channel")
            eventually(lambda: irc.targets("PART") == [channel], "Missing IRC PART for the seed channel")
            irc.confirm_part(conn, channel)
            state(cookie, record[0], "Archived")
            sign_out(cookie)
            status, _, page = request(path="/servers", cookie=cookie)
            check(status in (303, 401) and escape(name) not in page, "Signed-out profile was exposed")

        changed = dict(values, irc_server_name="Different seed", irc_host="localhost", irc_port=str(other.port),
                       irc_tls="false", irc_ca_file=str(directory / "unused-ca.pem"),
                       irc_connect_timeout_sec="1", irc_nickname="OtherNick", irc_channel="#new")
        for run in range(2):
            with irc.changed:
                irc.frames.clear()
            with application(executable, directory, changed):
                irc.wait(nickname, f"NICK :{nickname}")
                ping(irc, irc.connections[-1], nickname, f"saved-profile-{run}")
                check(irc.targets("JOIN") == [] and not other.connections, "IRC seed was reapplied")
                cookie = login(values)
                check_server_list(cookie, name)
                check(channel_rows(archive, values) == [(record[0], channel, 0, 0)], "Left channel was reseeded")
        with closing(sqlite3.connect(archive)) as db:
            profiles = db.execute("SELECT displayName, host, port, tls, caFile, registrationTimeoutSec, nickname,"
                                  " desiredConnection, originalProfile FROM ChannelServer WHERE userId=?",
                                  (values["user_id"],)).fetchall()
            check(profiles == [(name, values["irc_host"], irc.port, 1, values["irc_ca_file"], 7, nickname, 1, 1)],
                  "Restart changed or duplicated the saved profile")
            db.execute("UPDATE ChannelServer SET desiredConnection=0 WHERE userId=?", (values["user_id"],))
            db.commit()
        connections = len(irc.connections)
        with application(executable, directory, changed):
            wait_https()
            check_server_list(login(values), name)
        check(len(irc.connections) == connections and not other.connections, "Stopped profile opened a connection")
    finally:
        irc.close()
        other.close()
    print("PASS: authenticated server list, saved TLS profile, one-time channel seed and two restarts")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-server-profiles-") as temporary:
        directory = Path(temporary)
        certificate(directory, args.openssl)
        configured_profile(args.executable.resolve(), directory)
