# SudaGureum 0.3 implementation plan

Implement the [0.3 product plan](product-plan-0.3.md) in six stages on one IRC server. First check archive compatibility at startup. Next make the existing conversation addressable by channel. Then let the user join additional channels, leave them deliberately, follow their topics, and see which conversations have unread messages.

Each numbered item is an independently usable feature commit. Identify the user action and the result that verifies it. If a second result can be delivered and verified separately, give it its own commit. Include the storage changes, callers, browser behavior, and regression checks needed for each result together. Build from the sources being committed and run the checks for that item before committing, following the [contributor guidelines](../AGENTS.md). Use temporary data directories and observe the IRC fixture's transcript independently of the web page.

## Stage 1. Reject incompatible archives at startup

1. **Reject an incompatible archive at startup.** At server startup, check an existing `Archive.db` against the tables, columns, and constraints used by the current single-channel application. Perform this check before any archive write, IRC connection, or HTTPS listener. On a mismatch, report the archive path and the mismatch, explain how to start with a fresh archive, and exit with a nonzero status. Treat an unreadable archive as a startup error as well. When the file is absent, create the current [archive schema](../SudaGureum/DB.cpp) transactionally. A complete 0.2 archive is compatible at this commit.

   **Verify** through the server executable with a missing archive, a complete 0.2 archive, and a copy missing a required column. Check that the first two start and serve the configured conversation. For the incompatible copy, compare file contents before and after the attempt, check the exit status and diagnostic path, and verify that neither IRC nor HTTPS starts. Move the copy aside and confirm fresh startup with the same `User.db`.

## Stage 2. Open the existing conversation from a channel list

1. **Initialize and display the channel list.** Add channel records to the fresh archive schema and its compatibility check in the same commit. Give each record a stable web identity, its archive spelling, a desired membership flag, and an initial read position of zero. For a new account and server pair, register the configured channel and mark the pair initialized in the same transaction. On subsequent starts, load saved choices even when no channel is selected for automatic join. Show the channel list and conversation link on the signed-in page.

   **Verify** that the same complete 0.2 fixture now fails the startup check because it lacks the required channel table. Check that the file is intact. With a fresh archive, sign in, open the configured channel from the list, and restart twice. Verify that the entry appears once and saved read progress survives. Run the startup checks from stage 1 against the new schema as well.

2. **Address a conversation consistently from the browser to IRC.** Resolve the selected record under the session's account and server in [Application.cpp](../SudaGureum/Application.cpp). Carry that identity through history, pagination, gap links, live updates, availability, submissions, and result recovery. Replace first-channel lookups and shared feedback in [User.cpp](../SudaGureum/User.cpp) with channel-scoped calls. Keep the destination on queued writes, failure callbacks, and unpersisted outcomes. Reuse the [archive operations](../SudaGureum/Archive.h) that already accept server and channel. Keep existing unqualified 0.2 links and requests bound to their original configured channel. An unknown explicit channel must fail without falling back to another conversation.

   **Verify** the original URLs and the new channel link through the normal sign-in, send, echo, failure, live update, and restart paths. Check that an invalid channel reference yields no history or IRC write. Open a conversation in two tabs, sign out in one, and verify the old session loses access to the list, reads, and mutations. Apply this same session check and the existing CSRF protection to every new mutation in later stages.

## Stage 3. Join channels and switch conversations

1. **Join an ordinary channel from the signed-in list.** Accept one channel name per Join request. Validate it as a single IRC target and check the encoded line length. Serialize membership changes on the IRC execution path, resolve aliases with the connection's existing `sameChannel` rules, and preserve exact matching for unknown case mappings. Save the desired membership before issuing JOIN. Repeated or concurrent requests for equivalent names must find the same pending operation and archive. Show Joining until the client's own JOIN arrives. Route refusals to the affected channel, preserve transient retry behavior, and allow an explicit retry after a permanent refusal. Reload desired memberships on reconnect and process restart.

   The newly joined conversation must support the entire 0.2 exchange immediately. Bind the draft, pending submission ID, recovery text and update cursors to the selected channel. Full-page channel links can reuse the existing per-tab draft storage. Late poll and submission responses belong to the view that requested them. Keep collecting in all joined channels when the user switches views or signs out.

   **Verify** with two channels and a separate peer. Hold one JOIN, submit two equivalent join requests, and count one JOIN on the wire. Deny an invite-only join while the other channel remains usable. Alternate channels with a draft and a pending send, delay an echo or rejection until after switching, and check both histories and drafts. Send identical text to both channels. Disconnect and restart with both channels selected, then verify unattended collection in each.

2. **Join a keyed channel from the browser.** Add the optional key to the Join form and support correction after refusal. Send the key only with the IRC JOIN. The [IRC client](../SudaGureum/IrcClient.cpp) must redact sensitive command parameters before logging and use a safe refusal description if a server reply repeats the key. Keep keys out of URLs, browser storage, responses, history, and diagnostics.

   **Verify** product criterion 2 with a wrong key followed by the correct key. Delay confirmation and verify that the composer stays unavailable. Search logs, web responses, and conversation history for both test keys, including after a refusal.

3. **Restore keyed memberships without an open browser.** Retain the key needed for unattended rejoin in private server-side storage scoped to that membership. When the user corrects a refused key, update the stored key. Restore the selected channel with its key after IRC reconnect and process restart.

   **Verify** with two keyed channels and distinct keys. Close the browser, disconnect IRC, then restart the application. Observe each JOIN on the IRC fixture and confirm that new messages are collected in the correct channels. Verify that a corrected key replaces the previous one.

## Stage 4. Leave, retain history, and rejoin deliberately

1. **Leave a joined channel from its conversation.** Persist the leave choice and clear the stored channel key in one transaction before issuing PART. Disable further sends immediately and recheck membership before writing queued messages. Preserve the 0.2 outcome rules for writes already in flight. Show Leaving until own PART or loss of the connection settles membership. Keep history readable and Join available after the last departure.

   **Verify** duplicate clicks, a failed departure write, concurrent send and leave, and disconnect before PART confirmation. Restart with the last channel left and reopen its archive. Check that queued messages are not sent.

2. **Cancel a pending join.** Accept a cancellation during JOIN, retry, or disconnection. Save the choice and cancel scheduled retries. Reconcile a delayed own JOIN with the canceled choice without opening the composer.

   **Verify** by delaying a JOIN or a transient refusal, canceling from the web, then releasing the IRC response and reconnecting. Confirm that the canceled membership stays archived.

3. **Rejoin from the archived conversation.** Offer Rejoin on the same record, allow entry of a new key, and enable sending on the client's own JOIN.

   **Verify** that the original ID and history remain usable, retries do not duplicate JOIN, and sending resumes only on confirmation.

4. **Distinguish a deliberate absence from a collection outage.** Extend the existing collection intervals and their history rendering to show voluntary departure and subsequent resumption. Keep original message anchors and legacy outage links. Record a single boundary when a PART confirmation, disconnect, and startup recovery describe the same departure. A KICK or unsolicited own PART on a desired channel keeps the existing gap and retry behavior. Changes to one channel must leave the other channel's interval untouched.

   **Verify** criteria 3 and 6 with a planned absence, a forced kick, and an interrupted PART on separate runs. Compare the live page and the reopened archive, including an interval with no intervening messages. Run the existing [membership](../Test/irc_membership.py), [retry](../Test/irc_join_retry.py), and [collection](../Test/stage5_collection.py) checks.

## Stage 5. Follow the selected channel's topic

1. **Show the initial topic for the selected channel.** Use IRC replies 331 and 332 to distinguish a confirmed empty topic from a pending reply. If the initial names list finishes without a topic reply, query the topic once. Keep the last confirmed value per channel in memory and label it as last known after departure or connection loss, including while waiting for a reply after rejoining. Show the topic as plain text on the authenticated history page and in its live updates.

   **Verify** waiting, empty, and populated topics across two channels. Delay the new reply after rejoining and switch channels while a browser poll is outstanding. Check that each view shows the correct channel and freshness.

2. **Follow topic changes while the conversation is open.** Apply IRC TOPIC changes and removals to the selected channel even when no chat message arrives. A topic change on another channel must only update that channel's conversation.

   **Verify** criterion 5 by changing and clearing the topic from another IRC client. Include HTML characters and a change while the collector is disconnected. On rejoin, verify that the server's new value replaces the last known value.

## Stage 6. Count unread messages across channels and tabs

1. **Show per-channel counts and record reading progress.** Use the read position seeded in stage 2. Count archived incoming conversation messages after that position. Use the IRC client's own-identity decision at receipt and the outgoing submission association to exclude the user's messages, including unmatched own echoes. Keep topics, gaps and submission revisions outside the count. Read the counts for the channel list independently of the selected history's pagination and its existing “New messages” control.

   Advance the position through the highest archive ID actually displayed when the selected conversation is visible and following the live end. Send the channel and displayed ID in an authenticated, CSRF-protected acknowledgement. Validate the boundary against that channel and update it monotonically so delayed requests from another tab cannot move it backwards. Keep 64-bit IDs as decimal strings on the browser side. Listing channels, fetching a page, reading older entries, and polling from a hidden tab must leave progress untouched.

   **Verify** read progress in a real browser with a closed-browser interval and a process restart. Include own sends with and without echo, a topic change, sparse IDs, and a new incoming message between rendering and acknowledgement. Check that an older acknowledgement cannot clear the later message or restore an already cleared count. On a fresh archive, confirm that the count starts at zero and increases with the first unread incoming message.

2. **Refresh unread counts across open tabs.** Update every channel's count on the standalone channel list and in conversation navigation. Keep a list-only tab read-only. Order count snapshots and read acknowledgements so a delayed response cannot restore an older count.

   **Verify** criterion 4 with two tabs. Watch the other channel's count rise while reading the selected conversation, then open the other channel at its live end and observe both tabs clear without a reload. Delay an older response across a read acknowledgement and check that the accepted count stays current.

## Release acceptance

Run all seven [product acceptance scenarios](product-plan-0.3.md#acceptance-criteria) on the same x64 Release build. Use the local IRC server, a separate peer, two browser tabs, and temporary data directories for fresh startup, compatible restart, and incompatible-schema rejection. Run the [existing integration and browser suites](../README.md#testing) against that build. For history and pagination tests that previously expected a legacy archive to open, create the same conversation and gap data in a compatible fixture. Keep an original legacy fixture for the startup rejection check.

| Product criterion | Evidence to collect |
| --- | --- |
| 1. Switch and send | Peer transcript and both channel views after a delayed send result and a deliberate leave (stages 3–4). |
| 2. Handle join failures | JOIN attempts, per-channel reasons, corrected key, and send availability before and after confirmation (stage 3). |
| 3. Resume the chosen channels | JOINs after reconnect and restart, preserved leave choice, and distinct absence and outage intervals (stages 3–4). |
| 4. Count unread messages | Counts across tabs and restart, an older page that holds its position, and the visible live view that clears the count (stage 6). |
| 5. Follow the topic | Initial, changed, cleared, last-known, and refreshed topic states in the selected channel (stage 5). |
| 6. Check archive compatibility and leave the last channel | Startup error and intact incompatible file, fresh startup with the existing account, and an empty joined list with readable 0.3 history after a compatible restart (stages 1, 2, and 4). |
| 7. Enforce sign-in | After session revocation, exercise list, topic, counts, history, submission status, JOIN, PART, send, and read acknowledgements. Verify private data stays inaccessible, no stale request changes membership or read progress, and both channels continue collecting (stages 2–6). |
