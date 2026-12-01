"""Verify bounded live history, durable outcomes and authenticated catch-up."""

from contextlib import closing
import argparse
import json
from pathlib import Path
import re
import shutil
import socket
import sqlite3
import subprocess
import tempfile

from stage1_integration import check, write_config
from stage1_send import SendingIrc
from stage2_integration import eventually, ping
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_history import MessageTable, prepare
from stage3_setup import setup


ASSETS = {"live.js": (False, "text/javascript; charset=UTF-8"),
          "channels.js": (True, "text/javascript; charset=UTF-8"),
          "history.js": (True, "text/javascript; charset=UTF-8"),
          "history.css": (True, "text/css; charset=UTF-8")}


def check_assets(cookie, web_root):
    security_headers = {
        "Cache-Control": "no-store",
        "X-Content-Type-Options": "nosniff",
        "Referrer-Policy": "no-referrer",
        "Content-Security-Policy": "default-src 'none'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'",
    }
    for name, (protected, content_type) in ASSETS.items():
        path = "/" + name
        expected = (web_root / "static" / name).read_bytes().decode("utf-8")
        for session in (None, cookie):
            status, headers, body = request(path=path, cookie=session)
            check(all(headers.get(key) == value for key, value in security_headers.items()), (path, headers))
            if protected and session is None:
                check(status == 401 and headers.get("Content-Type") == "application/json; charset=UTF-8" and
                      json.loads(body) == {"error": "Sign in to continue."}, (path, status, headers, body))
            else:
                check(status == 200 and headers.get("Content-Type") == content_type and body == expected,
                      (path, status, headers, "Response differs from the configured file"))
            status, headers, body = request("POST", path, cookie=session)
            check(status == 405 and headers.get("Allow") == "GET" and
                  headers.get("Content-Type") == "text/html; charset=UTF-8" and "Method not allowed." in body and
                  all(headers.get(key) == value for key, value in security_headers.items()),
                  (path, status, headers, body))
    for path in ("/static/live.js", "/live.js/extra", "/static/../live.js", "/test.conf"):
        check(request(path=path, cookie=cookie)[0] == 404, (path, "Unregistered resource was accessible"))


def web_startup_cases(executable, directory, irc, values, web_root):
    missing = dict(values)
    del missing["web_path"]
    cases = [(missing, "web_path"), (dict(values, web_path=""), "web_path"),
             (dict(values, web_path=str(directory / "absent-web")), "web_path"),
             (dict(values, web_path=str(web_root / "static" / "live.js")), "web_path")]
    incomplete_root = directory / "missing-assets"
    shutil.copytree(web_root, incomplete_root)
    for name in ASSETS:
        asset = incomplete_root / "static" / name
        saved = asset.with_suffix(asset.suffix + ".saved")
        asset.rename(saved)
        config = directory / "invalid-web.conf"
        write_config(config, dict(values, web_path=str(incomplete_root)))
        try:
            assert_web_rejected(executable, directory, config, irc, name)
            asset.mkdir()
            try:
                assert_web_rejected(executable, directory, config, irc, name)
            finally:
                asset.rmdir()
        finally:
            saved.rename(asset)
    for settings, expected in cases:
        config = directory / "invalid-web.conf"
        write_config(config, settings)
        assert_web_rejected(executable, directory, config, irc, expected)
    # Local account setup must also work with no setting or with absent web files.
    for settings in (missing, dict(values, web_path=str(incomplete_root / "absent"))):
        write_config(directory / "test.conf", settings)
        result = setup(executable, directory, "")
        check(result.returncode == 0, result)


def assert_web_rejected(executable, directory, config, irc, expected):
    connections = len(irc.connections)
    with socket.socket() as reserved:
        reserved.bind(("127.0.0.1", 44444))
        reserved.listen()
        result = subprocess.run([str(executable), "--config", str(config)], cwd=directory,
                                capture_output=True, timeout=8)
    diagnostic = (result.stdout + result.stderr).decode(errors="replace")
    check(result.returncode != 0 and expected in diagnostic, diagnostic)
    check(len(irc.connections) == connections, "IRC started before resource validation")


def updates(cookie, after="0", revision="0", pending=None, collection_after="0"):
    path = f"/updates?after={after}&revision={revision}&collection_after={collection_after}"
    if pending:
        path += "&pending=" + pending
    status, headers, body = request(path=path, cookie=cookie)
    check(status == 200 and headers.get("Cache-Control") == "no-store", (status, body))
    check(headers.get("Content-Type") == "application/json; charset=UTF-8", headers)
    return json.loads(body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-live-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        irc = SendingIrc()
        values = prepare(args.executable.resolve(), root, irc, root, "#live")
        config_directory = root / "configuration"
        config_directory.mkdir()
        web_root = root / "web files \uad6c\ub984"
        shutil.copytree(values["web_path"], web_root)
        values["web_path"] = str(web_root)
        web_startup_cases(args.executable.resolve(), root, irc, values, web_root)
        archive = Path(values["data_path"]) / "Archive.db"
        try:
            with web_server(args.executable.resolve(), root, irc, values,
                            config_directory=config_directory) as conn:
                ping(irc, conn, "Collector", "live-joined")
                cookie = login(values)
                check_assets(cookie, web_root)
                live_script = web_root / "static" / "live.js"
                loaded_script = live_script.read_bytes()
                live_script.write_bytes(loaded_script + b"\n// Loaded after service restart.\n")
                check(request(path="/live.js")[2].encode("utf-8") == loaded_script,
                      "An asset changed without restarting the service")
                empty = updates(cookie)
                check(empty["messages"] == [] and empty["cursor"] == "0" and empty["available"], empty)
                check("Collecting messages." in empty["collection_status"], empty)
                _, _, page = request(path="/history", cookie=cookie)
                check('data-cursor="0"' in page and 'data-revision="0"' in page, "Empty snapshot cursor missing")
                style_status, style_headers, style = request(path="/history.css", cookie=cookie)
                check(style_status == 200 and style_headers.get("Cache-Control") == "no-store" and
                      style_headers.get("Content-Type") == "text/css; charset=UTF-8" and "#new-messages" in style,
                      "Arrival control stylesheet was not privately served")
                check(request(path="/history.css")[0] == 401, "Anonymous stylesheet response was not protected")
                check('id="new-messages"' in page, "Arrival control missing")
                check(request(path="/updates?after=0&revision=0")[0] == 401, "Anonymous updates leaked")
                for query in ("", "after=0", "after=-1&revision=0", "after=1.0&revision=0",
                              "after=9223372036854775808&revision=0", "after=0&revision=+1",
                              "after=0&revision=0&channel=elsewhere", "after=0&revision=0&pending=bad"):
                    check(request(path="/updates?" + query, cookie=cookie)[0] == 400, query)
                check(request("POST", "/updates?after=0&revision=0", cookie=cookie)[0] == 405,
                      "Updates accepted a write method")
                base = 9007199254741000
                expected = []
                with closing(sqlite3.connect(archive)) as db, db:
                    for index in range(205):
                        idx = base + index * 7
                        text = '<script>같은 시각 & "quoted" \'single\'</script>' if index == 0 else f"arrival {index}"
                        expected.append(str(idx))
                        db.execute("INSERT INTO Log(idx,userId,serverName,channel,logTime,nickname,logType,message) VALUES(?,?,?,?,?,?,?,?)",
                                   (idx, values["user_id"], values["irc_server_name"], "#live", 1234567890, "Peer<&>", 5, text))
                    for offset, user, server, channel, kind in (
                        (1, "other", values["irc_server_name"], "#live", 5),
                        (2, values["user_id"], "elsewhere", "#live", 5),
                        (3, values["user_id"], values["irc_server_name"], "#elsewhere", 5),
                        (4, values["user_id"], values["irc_server_name"], "#live", 4)):
                        db.execute("INSERT INTO Log(idx,userId,serverName,channel,logTime,nickname,logType,message) VALUES(?,?,?,?,?,?,?,?)", (base + offset, user, server, channel, 1234567890, "Hidden", kind, "hidden"))
                # Simulate a browser absent for more than two bounded pages; replay is repeatable.
                first = updates(cookie)
                check(len(first["messages"]) == 100 and first["more"], first)
                check(updates(cookie)["messages"] == first["messages"], "Repeated cursor was not stable")
                html = first["messages"][0]["html"]
                check("<script>" not in html and "&lt;script&gt;" in html and "Peer&lt;&amp;&gt;" in html, html)
                check(MessageTable('<table><tbody>' + html + '</tbody></table>').rows[0][2] ==
                      '<script>같은 시각 & "quoted" \'single\'</script>', html)
                received, cursor, sizes = [], "0", []
                while True:
                    result = updates(cookie, cursor)
                    received.extend(entry["id"] for entry in result["messages"])
                    sizes.append(len(result["messages"]))
                    cursor = result["cursor"]
                    if not result["more"]:
                        break
                check(received == expected and sizes == [100, 100, 5], (received, sizes))
                check(updates(cookie, cursor)["messages"] == [], "Caught-up poll repeated rows")
                _, _, page = request(path="/history?before=" + expected[100], cookie=cookie)
                check('data-cursor="' + expected[-1] + '"' in page and 'data-earlier="true"' in page,
                      "Earlier page did not capture the channel live end")
                # More than the old in-memory revision window must be recoverable after an outage.
                with closing(sqlite3.connect(archive)) as db, db:
                    for index in range(125):
                        db.execute("INSERT INTO OutgoingSubmission(userId,serverName,channel,submissionId,text,state) VALUES(?,?,?,?,?,?)",
                                   (values["user_id"], values["irc_server_name"], "#live", f"{index:032x}", f"attempt {index}", 1))
                changed = updates(cookie, cursor)
                check(len(changed["attempts"]) == 100 and changed["attempts_more"], changed)
                next_changes = updates(cookie, cursor, changed["revision"])
                check(len(next_changes["attempts"]) == 25 and not next_changes["attempts_more"], next_changes)
                with closing(sqlite3.connect(archive)) as db, db:
                    db.execute("UPDATE OutgoingSubmission SET state=2,error='late rejection' WHERE submissionId=?", (f"{0:032x}",))
                revised = updates(cookie, cursor, next_changes["revision"])
                check(revised["messages"] == [] and len(revised["attempts"]) == 1 and revised["attempts"][0]["state"] == "failed", revised)
                check(updates(cookie, cursor, revised["revision"], f"{500:032x}")["pending_missing"], "Missing submission was not recoverable")
                irc.send(conn, b":Collector!test@localhost PART #live :removed\r\n")
                ping(irc, conn, "Collector", "live-membership-removed")
                interrupted = updates(cookie, cursor, revised["revision"])
                check(not interrupted["available"] and "Collection stopped." in interrupted["collection_status"] and
                      any("Messages before this interruption" in gap["html"] for gap in interrupted["gaps"]), interrupted)
                irc.confirm(conn, "#live")
                eventually(lambda: updates(cookie, cursor)["available"], "Rejoin was not polled")
                # A different reader must see and persist transport uncertainty without a pending ID.
                _, _, page = request(path="/history", cookie=cookie)
                token = re.search(r'name="csrf" value="([a-f0-9]{64})"', page).group(1)
                transient_id = f"{777:032x}"
                with closing(sqlite3.connect(archive)) as db, db:
                    db.execute("CREATE TRIGGER block_live_result BEFORE UPDATE ON OutgoingSubmission "
                               "WHEN NEW.text='temporary result failure' BEGIN SELECT RAISE(FAIL, 'injected outage'); END")
                check(request("POST", "/send", {"id": transient_id, "text": "temporary result failure", "csrf": token}, cookie)[0] in (200, 202),
                      "Transient-failure submission was rejected")
                eventually(lambda: any(entry["id"] == transient_id and entry["state"] == "unknown"
                                       for entry in updates(cookie, cursor, revised["revision"])["attempts"]),
                           "Reading tab did not expose transient Unknown without a pending ID")
                with closing(sqlite3.connect(archive)) as db, db:
                    check(db.execute("SELECT state FROM OutgoingSubmission WHERE submissionId=?", (transient_id,)).fetchone()[0] == 0,
                          "Fixture did not prevent the fallback transaction")
                    db.execute("DROP TRIGGER block_live_result")
                updates(cookie, cursor, revised["revision"])
                with closing(sqlite3.connect(archive)) as db, db:
                    check(db.execute("SELECT state FROM OutgoingSubmission WHERE submissionId=?", (transient_id,)).fetchone()[0] == 3,
                          "Reading tab did not persist Unknown after storage recovery")
                    for index in range(205):
                        db.execute("INSERT INTO CollectionGap(userId,serverName,channel,afterMessageId,stoppedAt,resumedAt,uncertainStart) VALUES(?,?,?,?,?,?,0)",
                                   (values["user_id"], values["irc_server_name"], "#live", int(cursor), 1000 + index, 1001 + index))
                gap_ids, gap_cursor = set(), "0"
                while True:
                    delta = updates(cookie, cursor, revised["revision"], collection_after=gap_cursor)
                    check(len(delta["gaps"]) <= 100, "Collection delta exceeded its page bound")
                    gap_ids.update(gap["id"] for gap in delta["gaps"])
                    gap_cursor = delta["collection_cursor"]
                    if not delta["collection_more"]:
                        break
                check(len(gap_ids) == 206 and len(updates(cookie, cursor, collection_after=gap_cursor)["gaps"]) == 1,
                      "Gap catch-up lost history or idle read scanned old gaps")
                check(len(irc.wire_messages()) == 1, "Reading outcome updates replayed a write")
                sign_out(cookie)
                for name, (protected, _) in ASSETS.items():
                    check(request(path="/" + name, cookie=cookie)[0] == (401 if protected else 200),
                          (name, "Incorrect static resource access after sign-out"))
                check(request(path="/updates?after=0&revision=0", cookie=cookie)[0] == 401, "Signed-out updates leaked")
                check(request("POST", "/send", {"id": "f" * 32, "text": "forbidden", "csrf": "0" * 64}, cookie)[0] == 401,
                      "Signed-out tab sent")
            values["web_path"] = web_root.name
            with web_server(args.executable.resolve(), root, irc, values,
                            config_directory=config_directory):
                cookie = login(values)
                check_assets(cookie, web_root)
                persisted = updates(cookie, cursor, next_changes["revision"])
                check(any(entry["id"] == f"{0:032x}" and entry["state"] == "failed" for entry in persisted["attempts"]),
                      "Outcome revision did not survive restart")
                with closing(sqlite3.connect(archive)) as db, db:
                    plan = db.execute("EXPLAIN QUERY PLAN SELECT idx FROM Log WHERE userId=? AND serverName=? AND channel=? AND logType=5 AND idx>? ORDER BY idx LIMIT 101",
                                      (values["user_id"], values["irc_server_name"], "#live", int(cursor))).fetchall()
                    check(any("ChannelMessageId" in str(row) for row in plan), plan)
        finally:
            irc.close()
    print("PASS: configured static resources, startup rejection, absolute/working-directory paths and restart loading; authenticated bounded live reads, sparse 64-bit IDs, filtering, replay/catch-up, escaping, snapshot cursors, durable outcome revisions, collection changes and sign-out")


if __name__ == "__main__":
    main()
