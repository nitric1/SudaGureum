# SudaGureum 0.6 implementation plan

The [product plan](product-plan-0.6.md) moves web sources out of [Application.cpp](../SudaGureum/Application.cpp). Deliver each migration through its existing route, together with the resources, build rules and tests it needs. Split independently verifiable views or assets into separate commits under the [contributor guidelines](../AGENTS.md).

## Stage 1. Serve the four static files from the configured web directory

Start with `/live.js`. Place its source in `Web/static/live.js` and read `static/live.js` directly under the configured `web_path` once at service startup. Accept absolute paths and resolve relative paths from the process working directory. Before starting HTTPS or IRC workers, check that the setting is present and nonempty, that it names a directory and that each required file can be read. On failure, exit with a diagnostic naming `web_path` or the affected file. Keep command-line account setup independent of web resources.

In the first asset commit, add `web_path=./Web` to the [example configuration](../SudaGureum.conf.example) and document path resolution and the 0.5 upgrade step in the README. Update generated service configurations in the test fixtures to point at the checkout's web directory by absolute path. Both Visual Studio and CMake builds use the configured files in place.

| GET route | File in `static/` under `web_path` | Session | Successful content type |
| --- | --- | --- | --- |
| `/live.js` | `live.js` | Public | `text/javascript; charset=UTF-8` |
| `/channels.js` | `channels.js` | Required | `text/javascript; charset=UTF-8` |
| `/history.js` | `history.js` | Required | `text/javascript; charset=UTF-8` |
| `/history.css` | `history.css` | Required | `text/css; charset=UTF-8` |

Map each URL to its declared resource. Keep method checks, 401 responses, `Cache-Control: no-store`, `nosniff` and each page's content security policy. Only registered URLs are reachable. Build static and JSON responses without rendering an HTML wrapper that the caller then discards.

**Verify** startup with the executable, configuration and web root in distinct directories. Test an absolute root and a relative root resolved from the fixture working directory. Point `web_path` at disposable assets, change the CSS there, restart the same binary and observe the computed style. Exercise an omitted or empty setting, a nonexistent directory and a missing asset. Request each migrated route with and without a session and check methods, headers and response bytes. Extend the [live history fixture](../Test/stage3_live.py) and exercise the [browser suite](../Test/stage3_browser.py).

**Status: Complete.** All four routes serve startup-loaded files from `web_path`. The Release build, startup/path/access and session fixtures, and all four Chrome conversation/restart scenarios passed, including computed-style changes after editing disposable CSS without rebuilding.

## Stage 2. Render sign-in and shared page markup with Mustache

Introduce the header-only [kainjow/Mustache](https://github.com/kainjow/Mustache) implementation with the first page. Pin the dependency for both build paths and follow the project's shared-header convention. Load the required UTF-8 templates and validate their syntax and named partials at startup. Keep template lookup inside the set of deployed templates. Give concurrent requests separate render state and view data.

Serve `templates/login.mustache` from the same configured root on `GET /login` and signed-out `GET /`. Extract the common document opening and closing markup as partials. Render the failed-login state from the same page. Use ordinary escaped Mustache fields for raw display values and quoted attributes. Build internal link targets in C++ before inserting them. Use partials for nested markup so previously escaped strings or raw HTML placeholders are unnecessary. See the [Mustache manual](https://mustache.github.io/mustache.5.html).

Move generic redirect, method-error and form-feedback markup to shared templates as their callers migrate. Preserve status, redirect location, cookie handling and page-specific headers. C++ still authorizes the request, validates input and selects the result.

**Verify** the heading edit and restart from the product acceptance test. Request a template by URL and check that its source is inaccessible. Exercise bad template syntax and a missing partial. Run [account setup](../Test/stage3_setup.py) and the [authentication fixture](../Test/stage3_auth.py) for failed sign-in, successful sign-in, logout and expiry.

**Status: Complete.** Sign-in, document opening/closing, redirects, method errors and form feedback use deployed templates. Both build paths use the pinned Mustache v4.1 header. Startup validates required UTF-8 files, syntax, registered partial names and cycles, including references under inactive sections. Each request owns its render context and view data. MSBuild and CMake Release executables passed the startup and direct HTTPS template checks. Account setup, authentication, server and channel forms, native escaping, concurrent rendering and edited sign-in headings passed their fixtures.

## Stage 3. Extract management and list views

Move each view with its form actions, empty and error states, and any HTML fragments its HTTPS update routes return. Build view data from existing server and channel records. Supply only the fields the view displays or submits, including the current request's CSRF token where required. Preserve field names, revision tokens, DOM IDs and data attributes consumed by the scripts.

| View | Shared markup and behavior | Verification |
| --- | --- | --- |
| Servers | Render the profile editor, connection controls and join form. Reuse the row and join partials for `row_html` and `join_html` in the `/unread` settings response. | [Server profiles](../Test/server_profiles.py), [password handling](../Test/server_password.py) and [concurrent retry forms](../Test/server_retry.py) |
| Channels | Reuse navigation and channel rows on the list and wherever history embeds the list. Preserve join, part and rejoin destinations for each server/channel pair. | [Channel routing](../Test/channel_routing.py), [keyed join](../Test/keyed_join.py) and [part](../Test/channel_part.py) |
| Unread channels | Render each unread row with the same partial in the initial list and in the `row_html` field of `/unread-channels/updates`. | [Unread channels](../Test/unread_channels.py) |
| Mentions | Reuse mention rows for the page and `rows_html` in `/mentions/updates`. Preserve older-page boundaries and exact message links. | [Mentions](../Test/mentions.py) and [notifications](../Test/mention_notifications.py) |

Check full pages and direct HTTPS update responses, including cases where a known row is omitted. Run the relevant browser fixture with a live update while a form has focus. Keep structured WSS messages under the existing [conversation contract](conversation-api.md).

**Status: Complete.** Servers, Channels, Unread channels and Mentions use deployed templates. Initial pages and HTTPS update fragments share row and join partials, including channel navigation embedded in history. Server and NickServ password fields receive only their saved status and revision. The fixtures above and the multi-server scenarios passed with Chrome, covering focused and unsaved forms, known-row omissions, empty and older mention states, exact links, reads, notifications and restart. Editing five reusable partials in a disposable web root changed the corresponding pages and HTTPS fragments after restart.

## Stage 4. Extract history and verify the deployed application

Use a history template for signed-in `/` and `/history`. Render topic, membership, composer, collection gaps, message rows, pagination and invalid-link feedback from their existing data. Share message-row and collection-gap partials with the `html` fields in `/updates`. Preserve exact anchors, cursor attributes and deferred script order so the WSS client can continue from the initial page. Review the remaining HTTP handlers for embedded page markup before closing the migration.

**Verify** escaped text and quoted attribute values in initial pages and decoded JSON fragments, including non-ASCII text and literal HTML punctuation. Check empty, older and exact-message views with the [history](../Test/stage3_history.py) and [pagination](../Test/stage4_history.py) fixtures. Run the [browser conversation suite](../Test/stage3_browser.py) against the packaged executable. Start the packaged service and run the [independent API example](../Test/api_worked_example.py) against its HTTPS address with a fixture account and a replying IRC peer. Check reconnect recovery, a single send, visible-tab read progress and continued IRC collection after logout. Finish by repeating the product acceptance edits against an external directory selected by the fixture configuration. Switch the configured root, restart the service and check the heading at the same browser URL.

**Status: Complete.** Signed-in `/` and `/history` render `history.mustache`. Both the initial page and `/updates` render `history_row` and `collection_gap`. A fixture edited those partials, decoded the JSON and found the same fragments in the page, including escaped text, exact message anchors and gap links. The history, pagination and outage fixtures passed for empty, earlier and saved-message views. [Template fixture](../Test/web_templates.py) · [Outage history fixture](../Test/stage5_history.py)

## Release acceptance

All four [product criteria](product-plan-0.6.md#acceptance-criteria) passed on Windows x64 with a Release executable and its runtime DLLs in an isolated directory. The tests used temporary accounts and archives, local IRC peers, Chrome and the independent Python client.

| Product criterion | Observed result |
| --- | --- |
| Edit a screen through the configured directory | After edits to the external web files, a restart from a different working directory changed the login heading and the computed color of the history heading. Pointing `web_path` at a second directory selected its login heading at the same URL. The executable checksum stayed the same. Missing settings, assets and templates produced startup diagnostics. |
| Preserve access and privacy | Signed-out clients fetched `/live.js`. The other three assets required a valid session. Template URLs returned 404. Logout and expiry revoked private HTTPS and WSS access while IRC collection continued. |
| Manage servers and channels | Two servers with a same-name channel kept separate join, leave and message destinations. Chrome preserved an in-progress edit across live updates, and a paged mention opened the exact archived message. Edited row and join partials appeared in both the initial pages and HTTPS updates. |
| Read and reply | Chrome displayed the same Korean text, quotes, ampersand and angle brackets on live receipt and page reload. It recovered a draft across disconnect and acknowledged visible history. The independent client exchanged a reply with an IRC peer, recovered 53 entries after reconnect and repeated a saved attempt with exactly one IRC send across both runs. [API example fixture](../Test/read_wss.py) |

The final source review found all 23 deployed templates in the startup registry and all four static URLs mapped to files. The HTTP handlers contain no embedded page markup. The three deployed scripts retain their previous source text. Mustache can emit different whitespace and an equivalent apostrophe entity in HTML. Browser and decoded-fragment checks confirmed the displayed text, attribute values and link destinations. Both MSBuild and CMake Release executables passed the template fixture. The Windows CMake run used the locally configured native dependency paths.
