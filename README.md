# SudaGureum

SudaGureum runs on your own server and stays connected to IRC networks so you can catch up on conversations and reply from your browser.

## Setup

Before building from a Git checkout, run `git submodule update --init --recursive` to fetch the pinned dependencies.

Copy [SudaGureum.conf.example](SudaGureum.conf.example) to a local configuration file. Configure the IRC server, TLS, nickname and channel, the local `user_id`, HTTPS certificate and private key, and writable data and log directories. Relative paths are resolved from the process working directory.

Set `web_path` to this release's web resource directory, such as `web_path=./Web` when starting from the repository root. Absolute paths work from any working directory; relative paths use the process working directory, independently of the executable and configuration locations. Deploy the `templates/` and `static/` subdirectories together. Both Visual Studio and CMake builds read these files in place at startup and validate required template syntax, UTF-8 text and named partials before opening network workers. Restart the service after editing them. When upgrading from 0.5, add `web_path` to the existing configuration and deploy the matching `Web` directory. Account setup does not require web resources.

With IRC TLS enabled, `irc_host` must match the server certificate. Set `irc_ca_file` to a PEM CA bundle when the server uses a private CA.

Initialize the web account, then start the server:

```text
SudaGureum --config <file> --setup-account
SudaGureum --config <file>
```

Account setup prompts for a password; do not put it in command arguments or configuration. Use the same `user_id` when running the server.

Open `https://localhost:44444/`, or use your server's hostname remotely. Use a certificate trusted by the browser. Stop with Ctrl+C, Ctrl+Break on Windows, or SIGTERM on systems that support it.

Web sessions expire 24 hours after sign-in, without renewal from activity. Set `web_session_lifetime_sec` to a lifetime from 1 to 31536000 seconds to override this. Expiry and logout revoke the session on the server. Sign in again to continue. Restarting the process also invalidates sessions. IRC collection continues independently.

## Data

The configured `data_path` contains `User.db` for the web account and `Archive.db` for IRC server profiles, saved conversations, history, reading progress and send outcomes. On first startup for the configured user, the IRC settings supply the first server and channel. Later starts use the saved connection settings and channel choices. Keep `user_id` stable to access the same conversations. IRC text uses UTF-8.

Use the Servers page to add an IRC server, connect it and join channels. Each new server starts stopped. Changes to the host, port, TLS setting or nickname take effect on the next connection attempt. To apply them immediately, stop and reconnect the server. You can read saved history while its server is stopped.

The Servers page shows the state and failure reason for each connection. Temporary outages retry automatically. For a certificate verification failure or a refused nickname, correct the affected profile or its trust settings and select Retry. You can also select Retry during a temporary outage to reconnect immediately.

For unattended connections, `Archive.db` stores IRC server passwords, NickServ passwords and channel keys as readable text. Restrict access to the data directory and its backups. Use TLS to protect credentials in transit. Set, replace or remove either password on the Servers page. Changes apply on the next connection attempt.

Set a NickServ password to identify before joining saved channels. Leave the account field blank to identify for the nickname confirmed at registration. If the server refuses identification or sends no recognized confirmation within the connection timeout, check the profile and select Retry. See the [supported NickServ replies](Docs/implementation-plan-0.4.md#stage-8-identify-to-nickserv-before-automatic-join).

Enter startup commands on the Servers page, one native IRC command per line, such as `MODE MyNick +i`. After registration and any NickServ identification, each connection sends its saved list in order before joining channels. Edits take effect on the next connection. An empty list clears the setting. Command text is readable in the signed-in editor and in `Archive.db`.

Startup and account setup check both existing databases before creating or modifying either file or opening IRC or HTTPS. The archive layout changes in 0.9; existing archives created with an earlier schema are incompatible. The service reports the offending file and performs no migration.

Stop the service and back up the configured `data_path` as a set. Retain the incompatible `Archive.db` with any matching -wal, `-shm` or `-journal` files before choosing a fresh archive. Keep the compatible `User.db` and the same user_id. The configuration seeds the first server and channel. Earlier history, read positions, send outcomes, additional server profiles, credentials, startup commands and saved joins remain in the retained archive; re-enter settings needed by the new installation. Restrict access to retained archives and backups.

## Conversation API

Authenticated WSS account and conversation subscriptions are available at `/ws`. See the [client reference](Docs/conversation-api.md) for the protocol and independent Python client. Discover a saved channel or peer ID with `catalog.list`, then select it with `--server <key> --conversation <id>`:

```text
python -B Test/wss_client.py https://localhost:44444 --user-id owner --server <key> --conversation <id> --position-file private-position.json
python -B Test/api_worked_example.py https://localhost:44444 --user-id owner --server <key> --conversation <id> --state-directory private-client-state
```

The worked example sends once and retains its attempt for lookup on later runs. Keep each account and conversation in a separate private state directory.

Signed-in live pages offer opt-in mention notifications while a tab is open. They require a secure browser context with Notifications, IndexedDB and Web Locks support. The preference is saved for this account in the browser profile; blocked permission or unavailable coordination leaves the Unread mentions page usable. No browser push service is required, and closed tabs do not receive notifications.

## Testing

Integration tests require Python 3, OpenSSL on PATH, and an unused HTTPS port 44444. They use temporary data directories and local IRC fixtures. Run them sequentially:

```text
python -B Test/stage1_integration.py <executable>
python -B Test/archive_startup.py <executable>
python -B Test/server_profiles.py <executable>
python -B Test/server_connections.py <executable>
python -B Test/multiple_servers.py <executable>
python -B Test/server_settings.py <executable>
python -B Test/server_status.py <executable>
python -B Test/server_retry.py <executable>
python -B Test/channel_list.py <executable>
python -B Test/channel_routing.py <executable>
python -B Test/channel_join.py <executable>
python -B Test/keyed_join.py <executable>
python -B Test/channel_part.py <executable>
python -B Test/channel_topic.py <executable>
python -B Test/channel_unread.py <executable>
python -B Test/unread_channels.py <executable>
python -B Test/mentions.py <executable>
python -B Test/stage3_setup.py <executable>
python -B Test/stage3_auth.py <executable>
python -B Test/stage3_history.py <executable>
python -B Test/stage4_history.py <executable>
python -B Test/irc_identity.py <executable>
python -B Test/irc_modes.py <executable>
python -B Test/irc_join_retry.py <executable>
python -B Test/irc_membership.py <executable>
python -B Test/stage5_reconnect.py <executable>
python -B Test/stage5_history.py <executable>
python -B Test/http_connections.py <executable>
python -B Test/conversation_wss.py <executable> --native-check x64/WebSocketCheck/Release/WebSocketCheck.exe
python -B Test/account_wss.py <executable>
python -B Test/submission_wss.py <executable>
python -B Test/read_wss.py <executable>
python -B Test/stage1_send.py <executable>
python -B Test/stage1_echo.py <executable>
python -B Test/stage2_availability.py <executable>
python -B Test/stage2_outcomes.py <executable>
python -B Test/stage2_crash.py <executable>
python -B Test/stage3_live.py <executable>
python -B Test/web_templates.py <executable>
```

Archive tests also require the test reader. Build it in a Visual Studio developer shell using the application's dependency settings:

```text
msbuild Test/ArchiveRead.vcxproj /p:Configuration=Debug /p:Platform=x64
python -B Test/stage2_integration.py <executable> --archive-reader x64/ArchiveRead/Debug/ArchiveRead.exe
python -B Test/stage4_archive.py x64/ArchiveRead/Debug/ArchiveRead.exe
python -B Test/stage5_collection.py <executable> --archive-reader x64/ArchiveRead/Debug/ArchiveRead.exe
```

To exercise IRC read and write completion order with a controlled socket, build and run the transport test in the same shell:

```text
msbuild Test/IrcSend.vcxproj /p:Configuration=Debug /p:Platform=x64
python -B Test/stage1_transport.py x64/IrcSend/Debug/IrcSend.exe
```

Substitute `Release` for `Debug` when using a Release build.

For deterministic session expiry checks with a controlled clock, build and run `Test/SessionCheck.vcxproj` using the same configuration. For WebSocket parser and revocation checks, use `Test/WebSocketCheck.vcxproj`. Their executables are under `x64/SessionCheck/Debug/` and `x64/WebSocketCheck/Debug/`.

For native WHOIS correlation and controlled dispatch checks, build and run
[Test/WhoisCheck.vcxproj](Test/WhoisCheck.vcxproj) and
[Test/WhoisIrc.vcxproj](Test/WhoisIrc.vcxproj) with the same configuration.
Their executables are under x64/WhoisCheck/Release/ and x64/WhoisIrc/Release/.

For template escaping, partial lookup and concurrent rendering checks, build and run the template test against this release's web directory:

```text
msbuild Test/WebTemplatesCheck.vcxproj /p:Configuration=Release /p:Platform=x64
x64/WebTemplatesCheck/Release/WebTemplatesCheck.exe Web
```

To exercise the signed-in page in a real browser, make the Node.js `playwright` package available to Node and run the browser suite with an installed Chrome browser:

```text
python -B Test/stage3_browser.py <executable>
python -B Test/composer_state.py <executable> --browser-channel chrome
python -B Test/history_visibility.py <executable> --browser-channel chrome
python -B Test/mobile_drawers.py <executable> --browser-channel chrome
python -B Test/drawer_lifecycle.py <executable> --browser-channel chrome
python -B Test/mobile_toolbar.py <executable> --browser-channel chrome
python -B Test/mobile_peer_context.py <executable> --browser-channel chrome
python -B Test/native_pages.py <executable> --browser-channel chrome
python -B Test/stage3_browser.py <executable> --channel-actions-only
python -B Test/stage3_browser.py <executable> --channel-actions-only --action-labels
python -B Test/channel_reply_ownership.py <executable>
python -B Test/nickname_completion.py <executable> --browser-channel chrome
python -B Test/whois_wss.py <executable> --browser-channel chrome
python -B Test/server_profiles.py <executable> --browser-channel chrome
python -B Test/server_connections.py <executable> --browser-channel chrome
python -B Test/server_password.py <executable> --browser-channel chrome
python -B Test/nickserv.py <executable> --browser-channel chrome
python -B Test/startup_commands.py <executable> --browser-channel chrome
python -B Test/channel_routing.py <executable> --browser-channel chrome
python -B Test/multiple_servers.py <executable> --browser-channel chrome
python -B Test/server_status.py <executable> --browser-channel chrome
python -B Test/server_retry.py <executable> --browser-channel chrome
python -B Test/channel_join.py <executable> --browser-channel chrome
python -B Test/keyed_join.py <executable> --browser-channel chrome
python -B Test/channel_part.py <executable> --browser-channel chrome
python -B Test/channel_topic.py <executable> --browser-channel chrome
python -B Test/channel_unread.py <executable> --browser-channel chrome
python -B Test/unread_channels.py <executable> --browser-channel chrome
python -B Test/mentions.py <executable> --browser-channel chrome
python -B Test/mention_notifications.py <executable> --browser-channel chrome
```

To check rejection of a populated pre-0.9 archive while preserving its files and the compatible account:

```text
python -B Test/release_upgrade.py <executable>
```

On Windows, run service fixtures from the main checkout's x64/Release/SudaGureum.exe. Stop the service before replacing a build and leave the last tested executable in place. Fixture data and logs belong in separate directories.

## Plans

See the [0.1 product plan](Docs/product-plan-0.1.md) and [implementation plan](Docs/implementation-plan-0.1.md).

The [0.2 product plan](Docs/product-plan-0.2.md) and [implementation plan](Docs/implementation-plan-0.2.md) cover sending channel messages from the browser and following replies live.

The [0.3 product plan](Docs/product-plan-0.3.md) and [implementation plan](Docs/implementation-plan-0.3.md) cover managing multiple IRC channels from the browser.

The [0.4 product plan](Docs/product-plan-0.4.md) and [implementation plan](Docs/implementation-plan-0.4.md) cover managing multiple IRC servers from the browser and catching up on unread messages and mentions across servers.

The [0.5 product plan](Docs/product-plan-0.5.md) and [implementation plan](Docs/implementation-plan-0.5.md) cover a WebSocket API for live conversations, reconnect recovery and opt-in mention notifications.

The [0.6 product plan](Docs/product-plan-0.6.md) and [implementation plan](Docs/implementation-plan-0.6.md) cover serving Mustache templates, JavaScript and CSS directly from the directory specified by `web_path` in the configuration file.

The [0.7 product plan](Docs/product-plan-0.7.md) and [implementation plan](Docs/implementation-plan-0.7.md) cover extracting HTTP handlers and their shared view data from application startup while preserving the existing browser, WSS and database contracts.

The [0.8 product plan](Docs/product-plan-0.8.md) and [implementation plan](Docs/implementation-plan-0.8.md) cover live channel member lists, channel privileges, nickname completion and WHOIS lookups.

The [0.9 product plan](Docs/product-plan-0.9.md) and [implementation plan](Docs/implementation-plan-0.9.md) cover composer commands, channel operations and saved private conversations.

The [0.10 product plan](Docs/product-plan-0.10.md) and [implementation plan](Docs/implementation-plan-0.10.md) cover replacing the web pages served by the 0.9 service.

The [0.11 product plan](Docs/product-plan-0.11.md) and [implementation plan](Docs/implementation-plan-0.11.md) cover composer commands for managing channels, looking up members, getting help and exchanging IRC notices.
