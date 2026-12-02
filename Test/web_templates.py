"""Validate deployed Mustache files and exercise rendered HTTPS pages."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from html import escape
from html.parser import HTMLParser
from pathlib import Path
import shutil
import socket
import sqlite3
import tempfile

from fixture_sql import connect_archive, seed_gap, seed_submission
from channel_routing import response_json
from stage1_integration import check, config_text, write_config
from stage2_integration import MappingIrc, ping
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_live import assert_web_rejected
from stage3_history import MessageTable
from stage3_setup import PASSWORD, setup


LIST_PARTIALS = ("server_row", "server_join", "channel_row", "unread_row", "mention_row")
HISTORY_TEMPLATES = ("history", "history_row", "collection_gap")


class Elements(HTMLParser):
    """Inspect decoded text and attributes, including the surrounding form context."""

    def __init__(self, source):
        super().__init__(convert_charrefs=True)
        self.nodes, self.stack = [], []
        self.feed(source)

    def handle_starttag(self, tag, attributes):
        node = dict(tag=tag, attributes=dict(attributes), text="", parents=list(self.stack))
        self.nodes.append(node)
        if tag not in ("input", "meta", "link", "br", "hr", "img"):
            self.stack.append(node)

    def handle_data(self, text):
        for node in self.stack:
            node["text"] += text

    def handle_endtag(self, tag):
        for index in range(len(self.stack) - 1, -1, -1):
            if self.stack[index]["tag"] == tag:
                del self.stack[index:]
                break

    def by_id(self, identifier):
        return next(node for node in self.nodes if node["attributes"].get("id") == identifier)


def startup_cases(executable, directory, irc, values, web_root):
    config = directory / "invalid-template.conf"
    write_config(config, values)
    for path in sorted((web_root / "templates").glob("*.mustache")):
        saved = path.read_bytes()
        path.unlink()
        try:
            assert_web_rejected(executable, directory, config, irc, path.name)
        finally:
            path.write_bytes(saved)
        for broken in (b"\xff", b"{{#failed}}unclosed", b"{{/unopened}}", b"{{=x y=}}x",
                       b"{{#failed}}mismatch{{/other}}"):
            path.write_bytes(broken)
            try:
                assert_web_rejected(executable, directory, config, irc, path.name)
            finally:
                path.write_bytes(saved)

    page = web_root / "templates" / "login.mustache"
    saved = page.read_bytes()
    for broken in (b"{{> missing}}", b"{{#never}}{{> missing}}{{/never}}",
                   b"{{^failed}}{{> ../private}}{{/failed}}",
                   b"{{=<% %>=}}<%#never%><%> missing%><%/never%>",
                   b"{{#never}}{{> login}}{{/never}}"):
        page.write_bytes(broken)
        try:
            assert_web_rejected(executable, directory, config, irc, "login.mustache")
        finally:
            page.write_bytes(saved)

    opening = web_root / "templates" / "page_open.mustache"
    saved_opening = opening.read_bytes()
    opening.write_bytes(saved_opening + b"{{#never}}{{> login}}{{/never}}")
    try:
        assert_web_rejected(executable, directory, config, irc, "cyclic partial")
    finally:
        opening.write_bytes(saved_opening)
    print("PASS: required UTF-8 templates, syntax, inactive/alternate-delimiter partials and cycles fail before workers")


def page_headers(headers):
    check(headers.get("Content-Type") == "text/html; charset=UTF-8" and
          headers.get("Cache-Control") == "no-store" and
          headers.get("X-Content-Type-Options") == "nosniff" and
          headers.get("Content-Security-Policy") ==
          "default-src 'none'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'", headers)


def private_sources(cookie=None):
    for path in ("/login.mustache", "/templates/login.mustache", "/templates/page_open.mustache",
                 "/Web/templates/login.mustache", "/templates/../login.mustache",
                 "/templates/history.mustache", "/templates/history_row.mustache", "/templates/collection_gap.mustache"):
        status, _, body = request(path=path, cookie=cookie)
        check(status == 404 and "{{>" not in body, (path, status, body))


def check_list_partials(cookie):
    for path, names in (("/servers", ("server_row", "server_join")),
                        ("/channels", ("server_join", "channel_row")),
                        ("/history", ("server_join", "channel_row")),
                        ("/unread-channels", ("unread_row",)), ("/mentions", ("mention_row",))):
        status, _, page = request(path=path, cookie=cookie)
        for name in names:
            check(status == 200 and f"<!-- {name} -->" in page, (path, status, name))

    for path in ("/servers", "/channels", "/unread-channels", "/mentions"):
        status, _, page = request(path=path + "?unexpected=1", cookie=cookie)
        check(status == 400 and "feedback-template-marker" in page, (path, status))

    catalog = response_json(cookie, "/unread?settings=1")
    server, = catalog["server_names"]
    channel, = catalog["conversations"]
    unread, = response_json(cookie, "/unread-channels/updates")["channels"]
    mentions = response_json(cookie, "/mentions/updates")
    for fragment, name in ((server["row_html"], "server_row"), (server["join_html"], "server_join"),
                           (channel["row_html"], "channel_row"), (unread["row_html"], "unread_row"),
                           (mentions["rows_html"], "mention_row")):
        check(f"<!-- {name} -->" in fragment, f"Missing edited {name} in HTTPS update")
    # Native grouping must preserve the roots consumed by existing clients.
    for fragment, tag, attribute, value in (
            (server["row_html"], "li", "data-server-key", server["key"]),
            (server["join_html"], "div", "data-server-join", server["key"]),
            (channel["row_html"], "li", "data-channel-id", channel["conversation"]),
            (unread["row_html"], "li", "data-channel-id", channel["conversation"])):
        root = Elements(fragment).nodes[0]
        check(root["tag"] == tag and root["attributes"].get(attribute) == value, root)
    for fragment in (server["row_html"], server["join_html"]):
        parsed = Elements(fragment)
        for form in (node for node in parsed.nodes if node["tag"] == "form"):
            check(any(node["tag"] == "input" and node["attributes"].get("name") == "csrf" and
                      node["attributes"].get("value") and form in node["parents"] for node in parsed.nodes), form)


def check_history_templates(cookie, values, irc, conn):
    text = f"{values['irc_nickname']}: <script>구름 & \"quotes\" 'single'</script>"
    topic = "주제 <b>& \"quotes\" 'single'</b>"
    irc.send(conn, (f":Peer!user@localhost PRIVMSG {values['irc_channel']} :{text}\r\n"
                    f":local 332 {values['irc_nickname']} {values['irc_channel']} :{topic}\r\n").encode())
    ping(irc, conn, values["irc_nickname"], "history-templates-ready")
    archive = Path(values["data_path"]) / "Archive.db"
    with closing(connect_archive(archive)) as db, db:
        owner = (values["user_id"], values["irc_server_name"], values["irc_channel"])
        message_id = db.execute("SELECT MAX(idx) FROM Log WHERE conversationId=(SELECT idx FROM Conversation WHERE userId=? AND serverName=? AND kind='channel' AND target=?)", owner).fetchone()[0]
        for boundary, uncertain, reason, left in ((0, 0, 0, None), (message_id, 1, 0, 1001),
                                                 (message_id, 0, 1, 1000)):
            seed_gap(db, owner[0], owner[1], owner[2], boundary, 1000, 1002, uncertain, reason, left)
        seed_submission(db, owner[0], owner[1], owner[2], 'a' * 32, text, 2, topic)

    channel, = response_json(cookie, "/unread")["conversations"]
    channel_id = channel["conversation"]
    update = response_json(cookie, f"/updates?after=0&revision=0&conversation={channel_id}")
    for fragment in update["messages"]:
        check("<!-- history_row -->" in fragment["html"], fragment)
    check(MessageTable(update["messages"][-1]["html"]).rows[-1][2] == text, update["messages"][-1])
    check(len(update["gaps"]) == 3 and all("<!-- collection_gap -->" in gap["html"] for gap in update["gaps"]), update["gaps"])
    for fragment in update["messages"] + update["gaps"]:
        check("<script>" not in fragment["html"], fragment)

    for path in ("/", "/history", f"/history?conversation={channel_id}",
                 f"/history?conversation={channel_id}&message={message_id}"):
        status, headers, page = request(path=path, cookie=cookie)
        check(status == 200 and all(f"<!-- {name} -->" in page for name in HISTORY_TEMPLATES), (path, status))
        check(headers.get("Content-Security-Policy") == "default-src 'none'; script-src 'self'; connect-src 'self'; style-src 'self';"
              " form-action 'self'; frame-ancestors 'none'; base-uri 'none'", headers)
        elements = Elements(page)
        scripts = [node for node in elements.nodes if node["tag"] == "script"]
        check([node["attributes"].get("src") for node in scripts] == ["/live.js", "/channels.js", "/history.js"] and
              all("defer" in node["attributes"] for node in scripts), scripts)
        composer = elements.by_id("composer")
        check(composer["attributes"]["data-account"] == values["user_id"] and
              composer["attributes"]["data-server"] == values["irc_server_name"] and
              composer["attributes"]["data-kind"] == "channel" and
              composer["attributes"]["data-target"] == values["irc_channel"] and
              composer["attributes"]["data-latest"] == (f"/history?conversation={channel_id}" if "conversation=" in path else "/history"), composer)
        check(elements.by_id("topic-text")["text"] == topic, elements.by_id("topic-text"))
        check(elements.by_id(f"message-{message_id}")["attributes"]["data-archive-id"] == str(message_id) and
              MessageTable(page).rows[-1][2] == text, path)
        check(escape(text, quote=True).replace("&#x27;", "&apos;") in page and "<script>" not in page, page)
        check(any(node["tag"] == "p" and node["attributes"].get("data-submission-id") == "a" * 32 and
                  node["text"] == "Send failed: " + topic for node in elements.nodes), "Saved recovery text changed")
        # Selected conversation fields must not leak into navigation's server-wide Join form.
        join = next(node for node in elements.nodes if node["tag"] == "form" and
                    any("data-server-join" in parent["attributes"] for parent in node["parents"]))
        check("data-join-channel" not in join["attributes"] and "hidden" not in join["attributes"] and
              any(node["tag"] == "input" and node["attributes"].get("name") == "name" and
                  node["attributes"].get("type") != "hidden" and join in node["parents"] for node in elements.nodes), join)
        # Scoped gap links and HTML fragments must agree with the corresponding fresh page.
        if "conversation=" in path:
            check(all(fragment["html"] in page for fragment in update["messages"] + update["gaps"]), path)
        if "message=" in path:
            check("Message in context" in page and elements.by_id("history-messages")["attributes"]["data-earlier"] == "true", path)

    for path, status, channels in (("/history?conversation=invalid", 400, True), ("/history?conversation=9223372036854775807", 404, True),
                                   (f"/history?conversation={channel_id}&before=invalid", 400, False),
                                   (f"/history?conversation={channel_id}&message=9223372036854775807", 404, False)):
        actual, headers, page = request(path=path, cookie=cookie)
        page_headers(headers)
        check(actual == status and "feedback-template-marker" in page and
              ('href="/channels"' in page) == channels, (path, actual, page))
    print("PASS: edited history page/row/gap templates, initial and decoded JSON escaping, navigation Join scope, "
          "deferred script order, exact anchors, saved recovery and invalid-link feedback")


def rendered_cases(executable, directory, irc, values, web_root):
    page = web_root / "templates" / "login.mustache"
    source = page.read_text(encoding="utf-8")
    heading = "Sign in to \uad6c\ub984 &amp; IRC"
    source = source.replace("<h2>Sign in</h2>", "<h2>" + heading + "</h2>")
    source += "{{! > ignored-comment }}{{#failed}}failed-marker{{/failed}}{{^failed}}fresh-marker{{/failed}}"
    # A BOM and alternate delimiters are valid; partial lookup must use the engine's grammar.
    source = "\ufeff{{=<% %>=}}<%! > ignored-comment %><%={{ }}=%>" + source
    page.write_text(source, encoding="utf-8")
    feedback = web_root / "templates" / "feedback.mustache"
    feedback.write_text(feedback.read_text(encoding="utf-8") + "<p>feedback-template-marker</p>", encoding="utf-8")
    for name in LIST_PARTIALS + HISTORY_TEMPLATES:
        with (web_root / "templates" / (name + ".mustache")).open("a", encoding="utf-8") as partial:
            partial.write(f"\n<!-- {name} -->\n")
    with web_server(executable, directory, irc, values) as conn:
        for path in ("/", "/login"):
            status, headers, body = request(path=path)
            page_headers(headers)
            check(status == 200 and "<h2>" + heading + "</h2>" in body and
                  "fresh-marker" in body and "failed-marker" not in body and
                  body.startswith("<!doctype html>"), (path, status, body))
        private_sources()

        def render(index):
            if index % 2:
                status, headers, body = request("POST", "/login", {"user_id": "", "password": ""})
                expected, present, absent = 401, "failed-marker", "fresh-marker"
            else:
                status, headers, body = request(path="/login")
                expected, present, absent = 200, "fresh-marker", "failed-marker"
            page_headers(headers)
            check(status == expected and present in body and absent not in body, (index, status, body))

        with ThreadPoolExecutor(max_workers=8) as executor:
            list(executor.map(render, range(32)))
        status, headers, body = request("PUT", "/login")
        page_headers(headers)
        check(status == 405 and headers.get("Allow") == "POST" and "Method not allowed." in body,
              (status, headers, body))
        for path in ("/server/rename", "/server/add", "/server/edit", "/server/connect", "/server/stop",
                     "/server/retry", "/join", "/rejoin", "/part"):
            status, headers, body = request("POST", path, {})
            page_headers(headers)
            check(status == 401 and "feedback-template-marker" in body and 'href=' not in body,
                  (path, status, body))
        status, headers, body = request("POST", "/login", {})
        page_headers(headers)
        check(status == 400 and "feedback-template-marker" in body, (status, body))
        cookie = login(values)
        message = f":Peer!user@localhost PRIVMSG {values['irc_channel']} :{values['irc_nickname']}: hello\r\n"
        irc.send(conn, message.encode())
        ping(irc, conn, values["irc_nickname"], "list-rows-ready")
        check_list_partials(cookie)
        check_history_templates(cookie, values, irc, conn)
        for path, target, label in (("/server/rename", "/servers", "Servers"),
                                    ("/server/add", "/servers", "Servers"),
                                    ("/server/edit", "/servers", "Servers"),
                                    ("/server/connect", "/servers", "Servers"),
                                    ("/server/stop", "/servers", "Servers"),
                                    ("/server/retry", "/servers", "Servers"),
                                    ("/join", "/channels", "Channels"),
                                    ("/rejoin", None, None), ("/part", None, None)):
            status, headers, body = request("POST", path, {}, cookie=cookie)
            page_headers(headers)
            check(status == 400 and "feedback-template-marker" in body, (path, status, body))
            if target:
                check(f'<a href="{target}">{label}</a>' in body, (path, body))
            else:
                check('href=' not in body, (path, body))
        private_sources(cookie)
        sign_out(cookie)
        ping(irc, conn, values["irc_nickname"], "templates-finished")

    second = directory / "second-web"
    shutil.copytree(web_root, second)
    second_page = second / "templates" / "login.mustache"
    second_page.write_text(source.replace(heading, "Another configured sign-in"), encoding="utf-8")
    with web_server(executable, directory, irc, dict(values, web_path=str(second))):
        body = request(path="/login")[2]
        check("Another configured sign-in" in body and heading not in body, body)
    print("PASS: edited list partials on pages and HTTPS updates, form feedback, private sources, "
          "concurrent sign-in and root selection after restart")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    executable = args.executable.resolve()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-templates-") as temporary:
        directory = Path(temporary)
        certificate(directory, args.openssl)
        web_root = directory / "web files \uad6c\ub984"
        shutil.copytree(Path(__file__).resolve().parents[1] / "Web", web_root)
        irc = MappingIrc()
        values = config_text(directory, irc.port, False, "Templates", "#templates<&\"'")
        values["web_path"] = str(web_root)
        write_config(directory / "test.conf", values)
        check(setup(executable, directory, PASSWORD + "\n" + PASSWORD + "\n").returncode == 0, "Setup failed")
        try:
            startup_cases(executable, directory, irc, values, web_root)
            rendered_cases(executable, directory, irc, values, web_root)
        finally:
            irc.close()


if __name__ == "__main__":
    main()
