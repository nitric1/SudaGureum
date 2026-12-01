# SudaGureum 0.6 implementation plan

The [product plan](product-plan-0.6.md) moves web sources out of [Application.cpp](../SudaGureum/Application.cpp). Deliver each migration through its existing route, together with the resources, build rules and tests it needs. Split independently verifiable views or assets into separate commits under the [contributor guidelines](../AGENTS.md).

## Stage 1. Serve the four static files from the deployment directory

Start with `/live.js`. Move its script to `Web/static/live.js` and connect the existing handler to bytes loaded once at service startup. Resolve `Web/` relative to the running executable. Load the required files before starting the HTTPS listener or IRC workers. A missing or unreadable file must produce a diagnostic naming its path and a failed service start. Keep command-line account setup independent of web resources.

In the same change, stage the required files beside the actual output executable in the [Visual Studio project](../SudaGureum/SudaGureum.vcxproj) and [CMake build](../CMakeLists.txt). Track web files as build inputs so a web-only edit updates the build output even when the linker does not run. Document the executable and sibling directory as one deployment in the README when the first file becomes required. Add the remaining assets as their routes move.

| GET route | File in `Web/static/` | Session | Successful content type |
| --- | --- | --- | --- |
| `/live.js` | `live.js` | Public | `text/javascript; charset=UTF-8` |
| `/channels.js` | `channels.js` | Required | `text/javascript; charset=UTF-8` |
| `/history.js` | `history.js` | Required | `text/javascript; charset=UTF-8` |
| `/history.css` | `history.css` | Required | `text/css; charset=UTF-8` |

Map each URL to its declared resource. Keep method checks, 401 responses, `Cache-Control: no-store`, `nosniff` and each page's content security policy. Only registered URLs are reachable. Build static and JSON responses without rendering an HTML wrapper that the caller then discards.

**Verify** clean and incremental staging with both build systems. Copy the output to a temporary installation, launch from a separate fixture directory and request every migrated route with and without a session. Check methods, headers and response bytes. Change the deployed CSS, restart the same binary and observe the computed style in the browser. Exercise the missing-file case in the temporary copy. Extend the [live history fixture](../Test/stage3_live.py) and exercise the [browser suite](../Test/stage3_browser.py).

## Stage 2. Render sign-in and shared page markup with Mustache

Introduce the header-only [kainjow/Mustache](https://github.com/kainjow/Mustache) implementation with the first page. Pin the dependency for both build paths and follow the project's shared-header convention. Load the required UTF-8 templates and validate their syntax and named partials at startup. Keep template lookup inside the set of deployed templates. Give concurrent requests separate render state and view data.

Serve `Web/templates/login.mustache` on `GET /login` and signed-out `GET /`. Extract the common document opening and closing markup as partials. Render the failed-login state from the same page. Use ordinary escaped Mustache fields for raw display values and quoted attributes. Build internal link targets in C++ before inserting them. Use partials for nested markup so previously escaped strings or raw HTML placeholders are unnecessary. See the [Mustache manual](https://mustache.github.io/mustache.5.html).

Move generic redirect, method-error and form-feedback markup to shared templates as their callers migrate. Preserve status, redirect location, cookie handling and page-specific headers. C++ still authorizes the request, validates input and selects the result.

**Verify** the heading edit and restart from the product acceptance test. Request a template by URL and check that its source is inaccessible. Exercise bad template syntax and a missing partial. Run [account setup](../Test/stage3_setup.py) and the [authentication fixture](../Test/stage3_auth.py) for failed sign-in, successful sign-in, logout and expiry.

## Stage 3. Extract management and list views

Move each view with its form actions, empty and error states, and any HTML fragments its HTTPS update routes return. Build view data from existing server and channel records. Supply only the fields the view displays or submits, including the current request's CSRF token where required. Preserve field names, revision tokens, DOM IDs and data attributes consumed by the scripts.

| View | Shared markup and behavior | Verification |
| --- | --- | --- |
| Servers | Render the profile editor, connection controls and join form. Reuse the row and join partials for `row_html` and `join_html` in the `/unread` settings response. | [Server profiles](../Test/server_profiles.py), [password handling](../Test/server_password.py) and [concurrent retry forms](../Test/server_retry.py) |
| Channels | Reuse navigation and channel rows on the list and wherever history embeds the list. Preserve join, part and rejoin destinations for each server/channel pair. | [Channel routing](../Test/channel_routing.py), [keyed join](../Test/keyed_join.py) and [part](../Test/channel_part.py) |
| Unread channels | Render each unread row with the same partial in the initial list and in the `row_html` field of `/unread-channels/updates`. | [Unread channels](../Test/unread_channels.py) |
| Mentions | Reuse mention rows for the page and `rows_html` in `/mentions/updates`. Preserve older-page boundaries and exact message links. | [Mentions](../Test/mentions.py) and [notifications](../Test/mention_notifications.py) |

Check full pages and direct HTTPS update responses, including cases where a known row is omitted. Run the relevant browser fixture with a live update while a form has focus. Keep structured WSS messages under the existing [conversation contract](conversation-api.md).

## Stage 4. Extract history and verify the deployed application

Use a history template for signed-in `/` and `/history`. Render topic, membership, composer, collection gaps, message rows, pagination and invalid-link feedback from their existing data. Share message-row and collection-gap partials with the `html` fields in `/updates`. Preserve exact anchors, cursor attributes and deferred script order so the WSS client can continue from the initial page. Review the remaining HTTP handlers for embedded page markup before closing the migration.

**Verify** escaped text and quoted attribute values in initial pages and decoded JSON fragments, including non-ASCII text and literal HTML punctuation. Check empty, older and exact-message views with the [history](../Test/stage3_history.py) and [pagination](../Test/stage4_history.py) fixtures. Run the [browser conversation suite](../Test/stage3_browser.py) against the packaged executable. Start the packaged service and run the [independent API example](../Test/api_worked_example.py) against its HTTPS address with a fixture account and a replying IRC peer. Check reconnect recovery, a single send, visible-tab read progress and continued IRC collection after logout. Finish by repeating the product acceptance edits in a disposable installation containing only the shipped executable, its runtime dependencies and the deployed web files, with fixture configuration and data in a separate directory.
