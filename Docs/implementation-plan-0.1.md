# SudaGureum 0.1 implementation plan

Implement the [0.1 product plan](product-plan-0.1.md) in five stages. By the end of stage 3, a user can sign in and read messages received while away. At the end of stage 5, verify all four product acceptance criteria using a local IRC server and a browser.

## Working through the plan

Treat each row as a candidate feature commit under the [repository commit guidelines](../AGENTS.md). Check the current implementation first. If the behavior already exists, verify it before moving on. Split a row when its behaviors can be built and tested independently.

Stage the change and its related tests, inspect `git diff --cached`, and build from the sources to be committed. Run the applicable checks in the table before committing. Run the stage's completion scenarios on its final commit candidate. Record the result when verification alone completes an item.

## Stage 1. Stay in the channel with the browser closed

Keep the existing executable and configuration file as the entry points. Use a local IRC server, a separate sending client, a test HTTPS certificate, and an empty temporary data directory. Reuse this setup through stage 5.

| Item | Change | Verify before committing |
| --- | --- | --- |
| 1.1 Connect to the configured server and channel | Connect the existing `--config` option, `Configure`, `UserServerInfo`, and `Users::load`. Choose stable user and server identifiers for the archive. Document the host, port, TLS setting, nickname, and channel in the example configuration. Update the console sender to use the configured target so this intermediate build remains usable. | Change the settings and confirm the client joins the selected server and channel under the configured nickname. An invalid port or missing required value produces an explanation and stops startup. Verify that the connection uses the configured TLS setting. |
| 1.2 Run and shut down independently of standard input | Remove the console send loop. Connect the existing Asio signal handling, IRC shutdown, HTTP server stop, and worker thread joins. | Start with standard input at EOF and the browser closed. Confirm the client stays connected and answers PING. Request shutdown, verify both IRC and HTTP stop, and restart with the same configuration. |

Stage 1 is complete. The repeatable [local integration test](../Test/stage1_integration.py) covers configured plain TCP and TLS connections, a UTF-8 nickname, missing and invalid settings, incoming messages from a separate client, PING with standard input at EOF, HTTPS, and shutdown followed by restart with the unchanged configuration and listener. It also covers active HTTPS connections and shutdown during an unresponsive IRC TLS connection or stalled TLS handshake. The intermediate item 1.1 commit retains and tests the configured console sender; item 1.2 removes it.

## Stage 2. Archive channel messages and read them after a restart

This stage depends on joining the configured channel in stage 1. It can be tested before setting up a web account or opening a browser.

| Item | Change | Verify before committing |
| --- | --- | --- |
| 2.1 Archive incoming channel messages | In `User::onIrcClientChannelMessage`, check the connection, identify the server and configured channel, and pass the receipt time, sender nickname, and text to `Archive::insert`. Report write failures and continue receiving messages. | With the browser closed, send A and B. The archive for the configured user, server, and channel contains each message once, in order. A private message does not appear in the channel history. |
| 2.2 Cover collection across restarts with an integration test | Add a repeatable test using the executable's configuration and message-receiving paths and the existing SQLite read path. Reopen the same `Archive.db` after restarting. | Restart with the same data directory. Verify that A and B retain their timestamps, nicknames, and text and that C follows them. Repeat the test in a separate test directory. |

Stage 2 is complete. The [archive integration test](../Test/stage2_integration.py) checks ordinary channel messages, receipt times, nicknames, text, order, exact counts, private-message and unconfigured-channel exclusion, and UTF-8 data paths. It exercises default RFC1459 casing, advertised ASCII and strict RFC1459 mappings, mapping replacement/removal, and exact matching for unknown mappings. Database creation failures, SQLite exceptions, and unsuccessful inserts are reported without stopping PING handling or later collection.

The test restarts the executable with the same configuration and `Archive.db`, confirms that A and B retain all stored fields and IDs, and verifies that C follows them once. The test-only [archive reader](../Test/archive_read.cpp) invokes both existing `Archive::read` overloads before shutdown, after reopening, and after restart; it also checks user, server, and channel isolation. The complete persistence scenario runs again in a separate temporary directory. The [reader project](../Test/ArchiveRead.vcxproj) reuses the executable's sources and build settings with its own entry point and output directory. See the [README](../README.md) for commands.

## Stage 3. Sign in and read recent messages

Expose the stage 2 archive through the web interface. Use the authenticated account and server configuration to select the user, server, and channel for each history request.

| Item | Change | Verify before committing |
| --- | --- | --- |
| 3.1 Restore password verification | The format check in `Scrypt::check` currently rejects valid hashes. Correct validation and failure handling while preserving the existing functions and stored hash format. | A hash generated by `crypt` verifies only with the original password. Empty values and malformed hashes are rejected safely. [SCrypt.cpp](../SudaGureum/SCrypt.cpp) |
| 3.2 Initialize a single web account | Extend the existing CLI options with a local account setup command. Use the user identifier from 1.1 and `UserDB`. Prompt for the password and store its hash. | Create the account in an empty user database. Repeating setup preserves the existing account and hash. Verify the password again after restarting. |
| 3.3 Connect sign-in and sign-out | Use existing HTTPS form handling, `UserContext::authorize`, and `UserSessions`. Issue a session cookie, invalidate the server-side session on sign-out, and handle concurrent session lookup and removal safely. | Check successful and failed sign-ins, session recognition on a subsequent HTTPS request, and rejection of the old cookie after sign-out. The IRC connection stays active throughout. |
| 3.4 Show recent messages after sign-in | Connect authentication and channel history to the existing HTTP resource handler. Use the recent-message query to display ordinary messages in receipt order. Support empty history and manual refresh. Render nicknames and message bodies as text. | A and B from before the first sign-in and C from the signed-out period appear once each. Direct unauthenticated access reveals no message text. Check an empty channel and a message containing HTML characters. |

Item 3.1 is complete. The test-only [password checks](../Test/password_check.cpp) verify generated s1 hashes, the existing s0 format, the older s1 padding, wrong and empty passwords, malformed encodings, invalid lengths, and bounded scrypt parameters. Build [PasswordCheck.vcxproj](../Test/PasswordCheck.vcxproj) with the same dependency settings as the application, then run `x64/PasswordCheck/Debug/PasswordCheck.exe` (or its Release counterpart).

Item 3.2 is complete. Run `python Test/stage3_setup.py <executable>` to check the real `--setup-account` command in temporary directories. It checks empty, mismatched and interrupted input, retry, a password containing spaces, plus and Unicode, hash verification from a new process, repeated setup, a changed user identifier, and simultaneous setup processes. Existing accounts are preserved atomically.

Item 3.3 is complete. The [HTTPS authentication integration test](../Test/stage3_auth.py) exercises valid and invalid sign-ins through the form parser, malformed input and stored hashes, URL/body separation, plus/space/Unicode passwords, limits, secure cookie attributes, rotation, concurrent session lookup and logout, independent browser sessions, and process restart. It confirms that request logs contain no password or session key and that IRC still answers PING. The stage 1 HTTPS check now uses the public sign-in page.

Stage 3 is complete. The [recent-history integration test](../Test/stage3_history.py) receives A/B before the first sign-in, receives C while signed out, refreshes, and signs in after restarting with the same archive. The persistence scenario runs in two separate directories. It verifies UTC receipt times, nicknames, message text and exact order, escaped HTML, session isolation, empty history and the latest 100 ordinary messages. Nonmessage rows and other users, servers and channels are excluded before applying the recent limit. Concurrent reads and IRC receipt leave the client responsive. Anonymous history requests do not open the archive database, and all history responses are marked `no-store`.

## Stage 4. Read earlier history without losing messages at page boundaries

Extend the authenticated view from stage 3. Stored receipt times have one-second resolution. Use `Log.idx` as the page boundary so messages received in the same second can be distinguished.

| Item | Change | Verify before committing |
| --- | --- | --- |
| 4.1 Fetch earlier records by ID | Return the `idx` already selected by `ArchiveDB::fetchLogs`. Apply the same user, server, channel, and record-type filters to the latest page and to records older than the earliest ID on the current page. Preserve existing time-range and count queries and compatibility with existing database files. | Messages received in the same second across a page boundary appear once each. Results remain consistent when a message arrives during pagination and when the last page is short. |
| 4.2 Read earlier pages in the browser | Reuse the route and query parser and the authentication and display code from 3.4. Let the user continue into earlier history and refresh to see newly received messages. | Read all pages and compare the order and count with the sender's list. Check an invalid boundary value and direct access to an earlier page after sign-out. |

Item 4.1 is complete. Recent message reads now follow stored IDs, and earlier reads use an exclusive ID boundary with the same account, server, channel and message-type filters. The existing time-range and count APIs retain their behavior and return each record's stored ID. The [archive pagination test](../Test/stage4_archive.py) uses the original database schema, sparse IDs above the 32-bit range and same-second messages to check complete pages, a short final page, mixed-record filtering and arrivals between reads. Run it with the test reader as described in the [README](../README.md).

Stage 4 is complete. The authenticated history page links to earlier messages and returns to the latest page on refresh. The [history pagination integration test](../Test/stage4_history.py) compares all pages with 225 messages received through IRC, including an ACTION message on an earlier page, and receives another message during concurrent earlier-page reads. Existing mixed archives verify same-second boundaries, 64-bit IDs, filtering before the page limit, and both exact and short final pages. Invalid links return a private error page with a link back to the latest history. Earlier URLs require a valid session, including after sign-out and restart.

## Stage 5. Rejoin the channel and show gaps in the archive

Keep web history available during IRC outages. Collection resumes when the IRC server confirms **the client's own JOIN of the configured channel**.

| Item | Change | Verify before committing |
| --- | --- | --- |
| 5.1 Track collection status and gaps | Update collection state from the existing handlers for the client's own JOIN and for read and write errors. Open one gap when an active connection drops and close it on confirmed re-entry. Preserve existing SQLite data and record order. An open gap must remain identifiable across restarts. | Distinguish the client's JOIN, another user's JOIN, and repeated error notifications. Waiting for the first JOIN and an interruption in active collection have distinct states. Gap boundaries survive in a database containing older messages. |
| 5.2 Reconnect and rejoin automatically | Reuse `IrcClientPool` and the automatic JOIN after registration. Retry after a delay for both initial connection failure and loss of an established connection. Prevent duplicate connections and cancel pending retries on shutdown. | Start the IRC server late and verify that the client joins. Interrupt and restore an active connection. Verify one automatic re-entry and one archived copy of D. Request shutdown while a retry is pending and confirm it completes. |
| 5.3 Show collection status and gaps on the web | Extend the authenticated view from stages 3 and 4 to show the current status and where collection stopped and resumed. Users signing in later can identify the affected interval. | During an outage, read existing history and see the open gap. After re-entry, refresh or sign in again to see the closed gap and D. Check that the gap remains visible across page boundaries. |

Item 5.1 is complete. Collection starts only on the configured channel's own JOIN confirmation. Waiting for that first confirmation differs from an interruption after collection began. Additive state and gap tables preserve the original message schema and IDs; each gap records the preceding message ID and UTC stop and resume times. Duplicate errors cannot open another interval. Clean shutdown records the start of the offline interval, and an open interval survives restart. After an unclean exit, the last confirmed activity is retained with an explicit unknown interruption time rather than treated as an exact stop time.

The [collection lifecycle test](../Test/stage5_collection.py) checks held JOIN confirmation, other participants and channels, repeated JOIN and error notifications, an existing archive with 64-bit IDs, closed and open intervals, clean restart and process termination. The test reader returns collection state and gaps alongside the existing archive reads. Storage failures remain nonfatal and status writes are retried when receipt resumes.

Item 5.2 is complete. The connection pool retains one logical client and retries failed attempts after three seconds. Every attempt owns its resolver, socket, parser and receive buffer until its callbacks finish; callbacks from an earlier attempt cannot change the replacement connection. Registration rejoins the configured channel automatically, while collection still waits for its own JOIN confirmation. Shutdown cancels pending retries and resolution and aborts unfinished TCP or TLS connections.

The [reconnection integration test](../Test/stage5_reconnect.py) checks delayed initial connection failure, starting the IRC listener later, TCP and TLS transport loss with queued writes, repeated failed retries, one automatic re-entry and one D, temporary nickname refusal, resolver errors, history availability during an outage, and shutdown while a retry is pending. The stage 1 TLS and stalled-handshake shutdown checks also pass with reconnection enabled.

Item 5.3 is complete. Authenticated history shows whether collection is waiting for its first JOIN, active, stopped, or unavailable after a failed status update. Every page retains the UTC interruption intervals independently of the message limit, including open intervals and uncertain starts after an unclean exit. Context links include the last message before each interruption without exposing archive IDs in the page text.

Channel membership is tracked independently of the transport. The client retries temporary entry failures, records its own KICK or unexpected PART as a collection interruption, and resumes on its confirmed JOIN. See the [entry refusal tests](../Test/irc_join_retry.py) and [membership recovery tests](../Test/irc_membership.py).

The [collection history test](../Test/stage5_history.py) checks history availability during outages, open and closed intervals with the same anchor, all pages of 225 messages, context at page boundaries, later sign-in, restart, crash uncertainty, zero and maximum signed ID anchors, user/server/channel isolation, and status storage failure followed by recovery. All history, status and gap responses require authentication and retain the existing `no-store` policy.

## Release acceptance

| Product criterion | Final check |
| --- | --- |
| 1. Receive before the first sign-in | Stages 1 and 2 verify joining and storage. In 3.4, read A and B on the first sign-in page. |
| 2. Collect while the user is away and retain history after restart | Item 2.2 verifies persistence. Items 3.3 and 3.4 verify access control and receipt while signed out. Restart with the same data, sign in again, and read A, B, and C. |
| 3. Read earlier history and refresh | In 4.2, check same-second page boundaries and compare the order and count of the full history and newly received messages. |
| 4. Recover the connection | In 5.3, read history during an outage, observe automatic re-entry, receive D, and confirm the gap is visible on a later sign-in. |

Stage 5 and all four release acceptance criteria passed on the same Release build using a local IRC server, a separate sending client and Chrome. The browser scenario retained A/B/C through sign-out and restart, read all 225 messages across three pages with same-second boundaries, and showed outage history, automatic re-entry, one D, and the closed interval on later sign-in. Interruption context links included the last pre-gap message. The final stage 1–5, authentication and HTTP integration suites also passed.

The next priority is a plan for browser replies, including how sent messages and delivery failures appear in history.
