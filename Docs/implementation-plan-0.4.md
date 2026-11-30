# SudaGureum 0.4 implementation plan

The [0.4 product plan](product-plan-0.4.md) has nine stages. Stages 1–6 cover startup checks, saved server profiles, independent connections, unread channels and mentions. Stages 7–9 extend those profiles with a server password, NickServ identification and ordered startup commands.

Each numbered item delivers one independently verifiable commit. Include the schema, runtime, web and test changes needed for that behavior. Build and verify each commit on its own under the [contributor guidelines](../AGENTS.md). Use the signed-in web interface and an independent IRC peer to check what actually traveled on each connection. Exercise session revocation on every new private read and the existing CSRF protection on every new web mutation.

## Stage 1. Extend startup schema checks to the account database

Version 0.3 checked an existing `Archive.db` before IRC or HTTPS started, but first opened `User.db` during authentication. This allowed the server to create an archive and join IRC with an incompatible account database. The [startup tests](../Test/archive_startup.py) cover both database checks.

1. **Reject an incompatible account before opening or creating the archive.** In [DB.cpp](../SudaGureum/DB.cpp), add a read-only check for the current account schema, including its indexes and existing `UserServer` table. Call it from [Application.cpp](../SudaGureum/Application.cpp) before archive initialization, and from account setup before the `UserDB` constructor can create missing schema objects. Keep the existing archive check and fresh-file creation paths. If either existing file is incompatible, report its path and exit before changing either database or starting a network service. No database migration is required.

   **Verify** with an account fixture whose `User.passwordHash` column has been renamed. Run once with a compatible archive and once with no archive. Check the exit status and account path, unchanged existing files, no newly created archive, and no IRC connection or HTTPS listener. Check that account setup also rejects the fixture without modifying it. Run the existing archive startup suite as a regression check, including after later commits change the expected archive schema.

## Stage 2. Make the configured server a saved profile

1. **Show the seeded server on a signed-in server list.** Store profiles in `Archive.db` with an immutable per-account server key and a separate display name. Keep the existing account schema. In one transaction, register the configuration-seeded profile, its original channel and desired membership, and its intent to connect. Record which profile is the original one. Persist the host, port, TLS choice, configured trust settings, registration timeout and preferred nickname. On compatible restart load the saved profiles and channels. The absence of a desired channel or active connection must never trigger another seed.

   Reuse the existing server key in archive operations as an opaque identity throughout channels, keys, messages, submissions, gaps and read progress. Keep the globally unique channel IDs used in history URLs. In [User.cpp](../SudaGureum/User.cpp), load channel catalogs independently of creating a client. In [IrcClient.cpp](../SudaGureum/IrcClient.cpp), pass the selected profile's connection options into the client, including the CA and timeout currently read from global configuration. Keep HTTPS settings application-wide.

   **Verify** with an unchanged 0.3 configuration, a compatible account and a fresh archive. Check the profile in the browser, the registration nickname and single JOIN on the wire, and a TLS connection using the configured CA. Leave the initial channel, change valid IRC seed values in the file, and restart twice. The saved profile appears once, its endpoint is used, and the channel stays left. Keep a 0.3 archive fixture and verify rejection once its schema differs from this commit's schema.

2. **Rename a server without losing its conversations.** Let the user edit the display name on the server list. Show it immediately in the list, history and composer. Resolve links, channel controls, drafts and pending sends using stable identities. In particular, replace the first-server lookup in the conversation resolver: an explicit channel ID resolves to its owning server under the signed-in account. An unqualified legacy history link continues to resolve to the original profile's initial channel. An unknown explicit target fails without selecting a different conversation.

   **Verify** by saving a channel link, leaving a draft and delaying a send result. Rename the profile, reopen the link, then restart. Check the same history, read position, draft in the original tab, and send result. The peer should see no reconnect or repeated send on rename. Reuse [channel_routing.py](../Test/channel_routing.py) for explicit, legacy and invalid targets.

## Stage 3. Control connections from the server list

1. **Stop and resume the saved server.** Provide Connect and Stop on each profile. Persist the desired state before scheduling work. Serialize connection changes on the IRC worker and keep a single current attempt per profile. Stop must cancel pending DNS, registration and retry work, close only that client, disable sends and retain the channel catalog, desired memberships and keys. Ignore stale completions for a retired attempt while settling its outstanding submissions under the existing send-outcome rules. Record a single collection interruption for each affected joined channel. Connect restores desired memberships after registration. HTTPS and history stay available when all profiles are stopped.

   **Verify** by stopping while connected, while registering and while waiting to retry. Repeat Connect and Stop from two tabs and count connections and JOINs. Restart while stopped, read history, then reconnect and observe a keyed rejoin while a deliberately left channel stays left. Exercise a pending send across Stop and confirm its final or uncertain outcome without retransmission.

2. **Add a second server and use its channels independently.** Add an authenticated form for display name, host, port, TLS and preferred nickname. Reuse configuration validation for shared fields. Create a stopped profile with an empty channel catalog. The user can then connect and use its Join control. Give server operations and new-channel JOIN an explicit profile target. Replace remaining first-server assumptions in [Application.cpp](../SudaGureum/Application.cpp) and [User.cpp](../SudaGureum/User.cpp), including unread polling. Bind each channel operation and asynchronous response to the owning profile and channel. Keep recovery of unfinished submissions at application startup so adding a profile cannot reclassify a live send.

   **Verify** with two local IRC fixtures on distinct ports and a peer on each. Add B, confirm it emits no traffic until Connect, and join `#dev` on A and B with different keys and topics. Switch with a draft on A and a pending send on B. Verify both transcripts, send outcomes, topics and read acknowledgements. Refuse a join or interrupt A while B sends and collects. Inspect both histories for misplaced gaps or messages. Restart with A stopped and B connected, then sign out and confirm B still collects. Extend the [channel routing](../Test/channel_routing.py), [keyed join](../Test/keyed_join.py) and [send outcome](../Test/stage2_outcomes.py) checks as applicable.

3. **Edit a profile's connection settings.** Save validated host, port, TLS and preferred nickname from the server page. Apply these fields on the next connection attempt. State that timing beside the form, and let the user stop and reconnect an active profile to apply changes immediately. A failed validation leaves the entire saved profile intact. The immutable key keeps history and bookmarks attached when the host changes.

   **Verify** by editing B to use a second endpoint for the same network. Confirm its established connection continues until reconnect, the new endpoint receives the new registration, and the old link still opens the same history and read position. Repeat with an invalid port and check the saved values after restart.

## Stage 4. Explain and retry a failed connection

1. **Show each profile's connection status.** Publish stopped, connecting, connected, waiting to retry and needs attention on the signed-in server page. Derive connected from completed IRC registration. Expose a safe diagnostic for failures from resolution through TLS and registration. A transient outage schedules a retry for that profile. A certificate verification failure or exhausted nickname choices waits for user action. Capture terminal errors even when they occur during client creation. Preserve the desired connection choice separately from the live status.

   **Verify** with A's registration delayed, then with a broken connection, an untrusted certificate and a refused nickname. Observe the transitions in the browser and attempts on the wire. B must keep its connection and continue exchanging messages. Check that diagnostics, web responses, history and logs do not expose channel keys. Reuse the [IRC connection fixtures](../Test/stage1_integration.py).

2. **Retry the affected profile from its status.** Offer Retry while waiting or needing attention. Use the latest saved settings, supersede any scheduled attempt, and accept repeat clicks without overlapping clients. A later Stop cancels that choice; a delayed callback cannot restart it.

   **Verify** by correcting A's rejected nickname or TLS endpoint, retrying from two tabs and observing one successful registration and one rejoin per desired channel. Stop during a delayed retry, release its callback and restart. A stays stopped and B reconnects normally.

## Stage 5. Catch up across servers

1. **Open an account-wide unread channel list.** Reuse the incoming-message and read-position rules in [Archive.cpp](../SudaGureum/Archive.cpp) and [DB.cpp](../SudaGureum/DB.cpp). Query saved channels across all of the user's profiles, including stopped ones. Show only positive counts, with a server label, channel name and existing history link per row. Listing unread channels leaves read positions untouched.

   **Verify** by receiving two messages in A's `#dev` and three in B's while the browser is closed. Stop B, open the list and check both labeled counts. Open older history, then the live end on B. Reload the list and verify B clears while A retains two. Confirm own echoes, topics and collection markers do not add unread rows.

2. **Refresh the unread list across tabs.** Adapt the existing list polling and revision handling to update, insert and remove rows across profiles. Order snapshots and read acknowledgements consistently, and scope any partial update to its channel. A delayed poll must neither restore a cleared count nor clear an unseen newer message.

   **Verify** in two tabs using [channel_unread.py](../Test/channel_unread.py) and its browser suite. Keep the list open while a channel gains its first unread message and while the other tab catches up. Deliver an older snapshot late. Check both servers by channel ID and confirm cleared rows stay cleared after restart.

## Stage 6. Find unread nickname mentions

1. **List mentions and open the original message.** At receipt of an incoming channel conversation message, match whole nickname tokens against the client's confirmed current nickname. Reuse the connection's IRC case folding and its exact-match fallback for unknown mappings. Treat IRC nickname characters as part of the token so punctuation such as the colon in `nick: hello` delimits a mention while a longer nickname does not. Save the result atomically with the archived message, including the corresponding fresh-schema and compatibility changes in the same commit. Own echoes and outgoing submissions cannot create mention entries.

   Add a signed-in list of unread mentions across the user's profiles, ordered by archive message ID and paged for older results. Use the channel's existing read position. Each row identifies server, channel and sender and links to a history page anchored on that exact message, including messages outside the latest page. Validate the message against its owner and channel. Opening the list or an older passage leaves unread progress intact. Reuse the cross-tab refresh behavior so catching up on one channel removes just its read mentions.

   **Verify** with different nicknames and case mappings on A and B. Exercise a delimited nickname, a longer token, an own echo, a nickname used only on the other server, and an IRC-confirmed nick change. Check matches before and after the change, after restart and while a profile is stopped. Open a mention older than one history page, verify the anchor and surrounding messages, then read A to the live end and check that B's unread mentions remain. Extend [irc_identity.py](../Test/irc_identity.py) and the browser history tests.

## Stage 7. Register with a server password

1. **Save and use an optional password per server.** Extend the fresh `ChannelServer` schema and the signed-in add/edit forms. Support keeping, replacing and explicitly clearing the password. Use an opaque revision for conflicting edits from stale tabs; exclude saved secrets from form values, hidden fields and polling responses. Snapshot settings for each attempt. In [IrcClient.cpp](../SudaGureum/IrcClient.cpp), send one redacted `PASS` after transport setup (including TLS verification when enabled) and before either `NICK` or `USER`. Give password refusal (`464`) its own actionable diagnostic and wait for Retry.

   **Verify** using the browser and two IRC fixtures. Inspect the registration order, password omission, refusal, correction, Retry and explicit removal after restart. Edit an unrelated field from a stale tab and verify that it preserves the password. For this and each subsequent archive schema change, update fresh-schema fixtures and keep the preceding schema as a rejection case in [archive_startup.py](../Test/archive_startup.py). Check nonzero exit, file path, untouched databases and sidecars, and no network startup. Move the old archive aside and sign in with the existing account on a fresh archive.

## Stage 8. Identify to NickServ before automatic JOIN

1. **Wait for identification on the registered connection.** Add a separate optional NickServ password and account name to the profile using the same password-edit rules. On `001`, send one private `IDENTIFY` request to NickServ using the selected form. Separate registration from the automatic JOINs currently triggered by [User::onIrcClientConnect](../SudaGureum/User.cpp). With a password set, release those JOINs only after a recognized authentication success for the expected account on this attempt. Document the supported success and refusal replies; ignore unrelated notices. On refusal or a bounded timeout, end the attempt in **Needs attention**. Stop or connection replacement cancels the wait. Treat the request and any reply containing credentials as sensitive before logging or archiving.

   **Verify** password-only and explicit-account identification, an unset password, delayed success, unrelated replies, explicit refusal and timeout. Hold a keyed JOIN until success and count it on the wire. Stop while waiting, deliver the old reply, then reconnect with corrected credentials. Confirm only the new attempt can release its JOINs and B stays usable. Inspect browser responses, diagnostics, logs and history for fixture passwords.

   **Supported replies.** The server that sent the welcome can confirm login with `900 <nick> <user-mask> <account> :<text>`. SudaGureum also accepts a private English NOTICE from NickServ saying `You are now identified for <account>.` or `You are now logged in as <account>.` The recipient must match the current nickname and the reported account must match the expected account under the connection's IRC case mapping. NickServ may highlight the account in IRC bold.

   A private NickServ NOTICE saying `Invalid password for <account>.`, `Password incorrect.` or `Password authentication is disabled for this account.` ends the attempt. Server numeric `401` naming NickServ reports an unavailable service. Other notices leave identification pending until the profile's registration timeout expires. The identification wait gets its own full timeout after the welcome.

## Stage 9. Run ordered startup commands

1. **Edit and run a per-profile command list.** Add an ordered list to the fresh archive schema and a multiline editor to the server page. Parse one native IRC command per nonblank line, preserving parameters, trailing text and list order. Validate the complete list, including encoded IRC line length and disallowed control characters, before replacing the saved list atomically. Show validation errors by line number. Keep slash aliases and command interpretation out of the chat composer.

   Use the IRC client's write queue after `001` and any required NickServ success. Queue the saved commands in order ahead of automatic JOINs, once per connection attempt. Stop or disconnect discards remaining work for that attempt. A fresh registration starts its own list from the beginning. Send these lines outside the browser chat-submission path and suppress their raw text in logs and diagnostics.

   The editor accepts a command name in ASCII letters followed by native IRC parameters. A colon introduces trailing text, which keeps its spaces. Each UTF-8 line can occupy up to 510 bytes before the IRC line terminator. Empty lines and lines containing only spaces are skipped. The [IRC message format](https://modern.ircdocs.horse/#message-format) describes the wire syntax.

   **Verify** distinct lists on two servers, native parameters with spaces, an invalid middle line preserving the previous list, and clearing a list. Capture the order of NickServ identification, commands and keyed JOINs. Repeat with NickServ disabled. Reload and save in two tabs, interrupt the connection mid-list, then reconnect and restart. Check command counts separately for each attempt, absence of stale writes and absence of command text from logs and outgoing chat history.

## Release acceptance

Run all ten [product acceptance scenarios](product-plan-0.4.md#acceptance-criteria) on the same x64 Release build with temporary data directories, two local IRC servers, a peer per server and two browser tabs. Run the [existing integration and browser suites](../README.md#testing) with the new checks. Keep matching fixtures current as the archive schema changes and retain incompatible fixtures for rejection tests.

| Product criterion | Stages | Evidence |
| --- | --- | --- |
| 1. Start from the configuration file | 2, 3 | Initial registration and JOIN, both saved profiles after restart, saved Stop and Leave choices. |
| 2. Reject an incompatible database | 1, 2, 6–9 | Both rejection paths, unchanged files, no network startup, fresh archive with the existing account. |
| 3. Route by server and channel | 2, 3 | Two peer transcripts, draft and delayed result on their original channels, working bookmark after rename and endpoint change. |
| 4. Recover one connection | 3, 4 | Isolated gaps, retry cancellation, corrected registration, keyed rejoin and uninterrupted traffic on the other server. |
| 5. Catch up from one list | 5 | Distinct counts for two same-named channels, stopped-server history and consistent read progress in both tabs. |
| 6. Find the right mentions | 6 | Receipt-time nickname matches, context links, preserved results across restart and removal at the channel's read position. |
| 7. Keep collection independent of the web session | 2–9 | After logout, the old session cannot read private data or mutate profiles, connections, channels or read progress. Both peers' messages sent while signed out appear after sign-in. |
| 8. Register with a server password | 7 | Registration order, password refusal, correction and removal scoped to one profile. |
| 9. Identify before joining channels | 8 | Both identification forms, delayed keyed JOIN, refusal, timeout and secret handling. |
| 10. Run the saved command list on its own connection | 9 | [Browser and IRC fixtures](../Test/startup_commands.py) check authentication, JOIN ordering, edits and clearing across restart. The [controlled socket](../Test/irc_send.cpp) interrupts a list between writes. |
