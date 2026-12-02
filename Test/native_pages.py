"""Exercise semantic native pages and keyboard-only navigation without CSS."""

import argparse
from contextlib import closing
import os
from pathlib import Path
import subprocess
import tempfile

from stage1_integration import certificate, check
from stage2_integration import MappingIrc, ping
from stage3_auth import login, request, sign_out, web_server
from stage3_history import prepare
from stage3_setup import PASSWORD
from web_templates import Elements, page_headers


ROUTES = ("/channels", "/servers", "/unread-channels", "/mentions")
LIVE_CSP = ("default-src 'none'; script-src 'self'; connect-src 'self';"
            " form-action 'self'; frame-ancestors 'none'; base-uri 'none'")


def landmarks(body):
    parsed = Elements(body)
    for tag in ("main", "h1"):
        check(sum(node["tag"] == tag for node in parsed.nodes) == 1, (tag, body))
    check(any(node["tag"] == "h2" for node in parsed.nodes), body)
    check(not any(node["tag"] in ("style", "link") or "style" in node["attributes"]
                  for node in parsed.nodes), "Native page tried to load CSS")
    return parsed


def native_routes(cookie, values):
    for path in ROUTES:
        status, headers, body = request(path=path, cookie=cookie)
        check(status == 200 and headers["Content-Security-Policy"] == LIVE_CSP, (path, headers))
        parsed = landmarks(body)
        nav = next(node for node in parsed.nodes if node["tag"] == "nav" and
                   node["attributes"].get("aria-label") == "Account navigation")
        check({node["attributes"].get("href") for node in parsed.nodes
               if node["tag"] == "a" and nav in node["parents"]} == set(ROUTES), path)
        account = next(node for node in parsed.nodes if node["tag"] == "footer")
        check("Account: " + values["user_id"] in account["text"], account)
        check(any(node["tag"] == "form" and node["attributes"].get("action") == "/logout"
                  and account in node["parents"] for node in parsed.nodes), path)
        # With scripts disabled the real GET links and POST forms are still sufficient.
        if path == "/servers":
            for legend in ("Server name", "Connection controls", "Connection settings", "Credentials", "Startup commands"):
                check(any(node["tag"] == "legend" and node["text"] == legend for node in parsed.nodes), legend)
        if path == "/channels":
            check(any(node["tag"] == "legend" and node["text"] == "Join a channel" for node in parsed.nodes), path)
    for method, path, form, expected in (("GET", "/channels?invalid=1", None, 400),
                                         ("POST", "/server/edit", {}, 400),
                                         ("PUT", "/login", None, 405)):
        status, headers, body = request(method, path, form, cookie)
        check(status == expected, (path, status))
        page_headers(headers)
        landmarks(body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--browser-channel")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-native-pages-") as temporary, closing(MappingIrc()) as irc:
        directory = Path(temporary)
        certificate(directory, "openssl")
        values = prepare(args.executable.resolve(), directory, irc, directory, "#native")
        with web_server(args.executable.resolve(), directory, irc, values) as conn:
            for path in ("/", "/login"):
                status, headers, body = request(path=path)
                check(status == 200, (path, status))
                page_headers(headers)
                landmarks(body)
            cookie = login(values)
            native_routes(cookie, values)
            if args.browser_channel:
                subprocess.run(["node", Path(__file__).with_suffix(".cjs"), args.browser_channel],
                               env=dict(os.environ, SUDA_TEST_USER=values["user_id"], SUDA_TEST_PASSWORD=PASSWORD),
                               check=True, timeout=120)
            sign_out(cookie)
            for path in ROUTES:
                status, headers, body = request(path=path, cookie=cookie)
                check(status == 303 and headers.get("Location") == "/login" and
                      values["user_id"] not in body, (path, status))
                page_headers(headers)
                landmarks(body)
            ping(irc, conn, values["irc_nickname"], "native-pages-finished")
    print("PASS: native landmarks, account navigation, labeled forms, CSS restrictions, errors and session boundaries")


if __name__ == "__main__":
    main()
