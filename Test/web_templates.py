"""Validate deployed Mustache files and exercise rendered HTTPS pages."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import socket
import tempfile

from stage1_integration import check, config_text, write_config
from stage2_integration import MappingIrc, ping
from stage3_auth import certificate, login, request, sign_out, web_server
from stage3_live import assert_web_rejected
from stage3_setup import PASSWORD, setup


TEMPLATES = ("login", "page_open", "page_close", "redirect", "method_error", "feedback")


def startup_cases(executable, directory, irc, values, web_root):
    config = directory / "invalid-template.conf"
    write_config(config, values)
    for name in TEMPLATES:
        path = web_root / "templates" / (name + ".mustache")
        saved = path.read_bytes()
        path.unlink()
        try:
            assert_web_rejected(executable, directory, config, irc, name + ".mustache")
        finally:
            path.write_bytes(saved)
        for broken in (b"\xff", b"{{#failed}}unclosed", b"{{/unopened}}", b"{{=x y=}}x",
                       b"{{#failed}}mismatch{{/other}}"):
            path.write_bytes(broken)
            try:
                assert_web_rejected(executable, directory, config, irc, name + ".mustache")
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
                 "/Web/templates/login.mustache", "/templates/../login.mustache"):
        status, _, body = request(path=path, cookie=cookie)
        check(status == 404 and "{{>" not in body, (path, status, body))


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
    print("PASS: external template edits, root selection after restart, private sources, form feedback and concurrent sign-in render state")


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
        values = config_text(directory, irc.port, False, "Templates", "#templates")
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
