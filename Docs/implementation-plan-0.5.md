# SudaGureum 0.5 implementation plan

The [0.5 product plan](product-plan-0.5.md) makes a conversation usable through a documented WSS API. Deliver the read and recovery paths first, move the built-in views to those paths, then move sends and read acknowledgements. Add opt-in mention notifications once all tabs receive consistent mention and read state. The frontend stays in SudaGureum for this release.

Each numbered item below is an independently buildable feature commit. Include its callers, documentation and focused tests together. Build the application and run the affected tests before each commit under the [contributor guidelines](../AGENTS.md). For API features, the normal entry point is the authenticated endpoint. Maintain a short client reference and an independent test client from the first operation onward. The client may sign in through HTTPS and use the issued cookie without loading a page.

## Stage 1. Open a session-bound WebSocket and discover channels

1. **Expire web sessions server-side.** [UserSessions](../SudaGureum/Session.h) currently allocates, looks up and removes sessions without an expiry time. Give each session an expiry, document the chosen lifetime, and use the same revocation path for expiry and logout. Enforce expiry on lookup even if timer processing is delayed. Make time controllable in the fixture so a test can expire one session while another remains signed in.

   **Verify** through HTTPS with the [authentication fixture](../Test/stage3_auth.py). A previously valid cookie loses both read and mutation access on expiry. Explicit logout still works, signing in again issues a usable session, and messages arriving throughout remain in the IRC archive.

   **Implemented:** sessions use a fixed steady-clock deadline, defaulting to 24 hours after sign-in. A one-second timer removes expired sessions, and lookups enforce their deadlines independently. The authentication fixture covers expiry through HTTPS. `Test/SessionCheck.vcxproj` injects time to check the exact lookup deadline without a timer and independent session expiry.

2. **List the signed-in user's servers and channels over WSS.** Restrict the upgrade in [HttpServer.cpp](../SudaGureum/HttpServer.cpp) to the TLS endpoint `/ws`. Validate the session cookie and expected browser origin before accepting. Hand the session identity to [WebSocketConnection](../SudaGureum/WebSocketServer.cpp). Track open connections per session so revocation closes idle sockets and cancels queued application work. Check session validity when dispatching requests and before delivering private data. Detach closed connections without affecting IRC.

   Deliver the discovery operation and its client reference together. Define a JSON request with a correlation ID and operation, a matching result or typed error, and a distinct unsolicited event form. Return stable server keys, channel IDs and display names using the signed-in account's catalog. Encode archive IDs and revision counters losslessly for JavaScript. Select public fields explicitly. Keep cookies, credentials, channel keys, startup commands and raw request payloads out of diagnostic logs.

   **Verify** two signed-in sockets discover two distinct channels named `#dev`. Use the independent client to correlate concurrent requests, handle an unknown operation and close normally. Exercise session and origin rejection, frame fragmentation and control frames, bounded input and clean shutdown on the real TLS listener. Log out, then repeat with expiry while sockets are idle. Verify both close, later requests fail, a different session stays usable and fixture secrets stay out of responses and logs. Extend the [connection tests](../Test/http_connections.py).

   **Implemented:** authenticated TLS `/ws` discovery, session revocation observers and bounded WebSocket transport are available with the [client reference](conversation-api.md) and independent `Test/wss_client.py`. Listener coverage extends `Test/http_connections.py`, and `Test/WebSocketCheck.vcxproj` exercises parser bounds and revocation with controlled time.

## Stage 2. Follow a channel and recover missed changes

1. **Open recent history and follow it without a gap.** Resolve the requested channel under the signed-in account and verify its owning server. Reuse [Archive](../SudaGureum/Archive.h) recent and later-message reads. Return structured entries with IDs, timestamps, sender, kind, direction and text. The current `/updates` route in [Application.cpp](../SudaGureum/Application.cpp) embeds HTML for entries and collection gaps. Keep presentation in the client.

   Register interest before taking the snapshot, collect change signals during the read, then drain committed archive entries after the last returned ID. Serialize snapshot and subsequent deliveries on the connection and advance a cursor only through entries actually delivered. Publish changes after the archive write commits. Schedule delivery outside IRC and archive locks. Switching the selected channel replaces the subscription and identifies its generation in replies and events so late deliveries can be discarded.

   **Verify** through the independent client. Arrange arrivals before, during and after the initial read, including enough to cross a page boundary. Observe every entry once, in archive order. Switch between identical channel names with one delivery held, and reject a mismatched server/channel pair. A stopped server's saved history still opens.

   **Implemented:** `conversation.open` registers an archive observer before its recent snapshot and follows committed messages in 50-entry batches. `Test/conversation_wss.py` checks the TLS handoff, ordering, generation-scoped switching, ownership and stopped history through the independent client.

2. **Deliver changes to conversation state.** Extend the subscription with topic, membership, send availability and feedback, collection state and gaps, and changes to recorded submission outcomes. Reuse the [User](../SudaGureum/User.h) queries and archive records behind the existing HTTP routes. Wake subscribers on transitions from IRC, web controls and send completion, including transitions that produce no message. Include updates to an existing gap when collection resumes. Preserve the difference between a web outage and an IRC interruption.

   **Verify** a topic change, refused join, successful rejoin, interrupted collection and resumed collection without sending chat text to trigger delivery. Submit through the existing web form and observe the recorded outcome through WSS. Interrupt server A while a peer continues chatting on B. Only A shows an IRC collection gap. Reuse the [topic](../Test/channel_topic.py), [membership](../Test/irc_membership.py) and [collection](../Test/stage5_collection.py) fixtures.

   **Implemented:** conversation batches include transient channel state, bounded durable submission changes and upserted collection gaps. Producers notify after IRC transitions, asynchronous web controls and send completion. `Test/conversation_wss.py` verifies quiet state transitions, gap resumption, HTTPS submission outcomes and independent collection across servers.

3. **Resume from the client's last applied state.** Document the continuation position for the conversation, including the message boundary and progress for submission and collection changes. Reconcile current transient state on reconnect. Bind positions to their conversation and distinguish process-local revisions across restarts. When a position cannot be resumed, return an explicit fresh-state result and document how to reopen. Where its archive boundary is valid, recover missed messages from that boundary even if transient revisions need resetting. Bound catch-up batches and pending output for a slow socket. A client that falls behind can reconnect and resume while other clients continue.

   **Verify** a disconnect after delivery but before the client saves its position, overlapping replay, more than one batch offline and a service restart with the same archive. Apply entries by stable identity and advance positions only after applying a complete batch. Exercise stale and invalid positions, the fresh-state path and a slow reader alongside a healthy one. Revoke a session with catch-up pending and verify delivery stops.

   **Implemented:** conversation-scoped positions carry durable message/submission/gap progress and a process epoch for transient state. Resumes preserve valid message boundaries, expose explicit fresh-state decisions and signal catch-up completion. Fresh opens use bounded current context. The independent client applies stable identities and optionally saves positions; TLS restart/replay coverage and deterministic held-transport tests verify bounded paging, a healthy peer and queued revocation.

## Stage 3. Publish account-wide status, unread channels and mentions

1. **Follow the server and channel catalog.** Add an account subscription to the same socket as the selected conversation. Send initial catalog and connection state, followed by changes to labels, channels, membership and connection diagnostics. Cover profile edits and controls from HTTPS and state transitions from the IRC worker, including retry timing or eligibility needed by the existing Servers page. Keep saved editor values in the signed-in settings flow and preserve concurrent edit checks.

   **Verify** adding, renaming, stopping and retrying one server while following the other. A status change with no chat traffic must reach the independent client. Reconnect after a rename and a new join, and check the catalog against the saved profiles. Reuse [server status](../Test/server_status.py) and [server retry](../Test/server_retry.py).

   **Implemented:** `account.open` and `account.batch` publish the public catalog, disambiguated labels, channel membership, connection diagnostics and retry eligibility on the selected conversation's socket. An opaque edit token invalidates saved settings without publishing editor values. Worker and HTTPS producers wake bounded fair delivery; `Test/account_wss.py` covers real TLS changes and reconnect, and held-transport checks cover coalescing and conversation recovery.

2. **Follow unread counts and mentions.** Publish account-scoped unread and mention snapshots and changes using `Archive::unreadCounts` and `Archive::unreadMentions`. Include stable message targets, read positions and revisions so a delayed update cannot restore a cleared mention. Handle the currently displayed mention page as entries arrive or are read. Publish after incoming messages and successful read acknowledgements, including acknowledgements made through the existing HTTP path. On re-subscription, return current account state even if the selected conversation has no missed entries.

   **Verify** with the [unread](../Test/unread_channels.py) and [mention](../Test/mentions.py) fixtures. Read on A while B receives a mention, reconnect one client while the other advances its read position, and open a mention older than the first history page. Check independent counts, exact message targets and receipt-time nickname matching.

   **Implemented:** account batches include atomic unread counts/read positions and a bounded current or older mention page at one mutation revision. Incoming messages and advancing HTTPS read acknowledgements wake subscriptions; snapshot reads and repeated acknowledgements do not mutate revisions. The independent client fences delayed account/read results, and `Test/account_wss.py` verifies receipt-time matching, exact older targets, concurrent cross-channel reads/mentions and reconnect after another session reads.

## Stage 4. Make the built-in browser the first live API client

1. **Move conversation pages to one WSS connection per tab.** Share the tab's connection between the account and conversation subscriptions. Render structured history and gaps with text-safe DOM operations. Keep the existing HTTPS first page, older pages and anchored links usable. Reconcile initially displayed entries with the WS snapshot by ID. Replace the history poll with the new subscriptions and retire its HTTP retry timer. Preserve the HTTPS send, lookup and read actions until their WS equivalents arrive in Stage 5.

   Reconnect with backoff and the last applied positions. Preserve the draft, pending submission ID, scroll anchor and latest-follow mode. Count newly recovered incoming messages once, including across multiple batches. Show web reconnect progress separately from each IRC server's state. An expired session ends reconnection until sign-in. Close the tab's subscriptions on navigation and restore them correctly when returning to a cached page.

   **Verify** in Chrome with the [browser history](../Test/stage3_browser.py) and [multiple-server](../Test/multiple_servers.py) fixtures. Disconnect the web transport with a draft and an older passage visible. Deliver three messages and restore the connection. Verify the count, order, scroll anchor and draft, then follow to the latest entry. Hold an old channel's delivery while navigating. Check formatted and escaped text, the page's connection policy, one active socket and zero periodic HTTP update requests on the conversation page.

   **Implemented:** conversation pages share one tab WSS client for account and conversation subscriptions, continuing from the HTTPS message boundary. Structured text-safe rendering, stable IDs, generation fences and saved applied positions preserve drafts, pending HTTPS submissions, older passages and exact anchors through recovery. Page-cache restoration resumes the subscriptions. Session checks occur only after transport failure; quiet connected pages make no update reads. HTTPS sends, submission lookup and visible read acknowledgements remain available.

2. **Move the server, channel, unread and mention pages to account subscriptions.** Replace their poll loops with the same tab client. Preserve list ordering, older mention pages, active edits and existing HTTPS management forms. Update browser fixtures that currently delay HTTP responses through [hold_response.cjs](../Test/hold_response.cjs) as each view moves. Delay, drop or reorder application deliveries in the fixture where the original regression involved stale state. Retain direct HTTP regression coverage for routes that remain available.

   **Verify** each signed-in live view on a quiet server, then change state from another tab or IRC peer. Inspect network traffic over several former poll intervals for one active WSS connection per tab and zero recurring HTTP update reads. Read older history, open an exact message link and edit server settings through HTTPS. Existing forms and in-progress edits must still work when an event arrives.

   **Implemented:** server, channel, unread-channel and mention views now follow the account subscription through the shared tab client. Stable DOM rows retain focus and active form values. Saved server editor snapshots refresh through HTTPS only after an edit-token invalidation, with response fencing, a bounded retry budget and an explicit retry action. Older mention boundaries and cross-tab read revisions remain monotonic. `Test/live_view.cjs` measures one actual WSS transport and no recurring update reads across former poll intervals on all four views; existing fixtures retain direct HTTPS coverage and replay delayed account deliveries.

## Stage 5. Send messages and acknowledge reading over WSS

1. **Send and recover a submission through the same API.** Deliver the send and lookup operations with the browser composer and the independent client. Route them through `User::submit` and `User::submission` with the existing channel ownership, content validation, durable reservation and conflict rules. A request ID matches one WS reply. The browser-generated submission ID identifies one attempted IRC send across requests, lost replies and reconnects. Persist the ID and text in the tab before submitting. Use lookup to settle a lost response. An absent or indeterminate result preserves the text for the user's decision. Transport reconnection must never enqueue a second IRC send.

   **Verify** by letting the peer receive a message, dropping WSS before its result reaches the browser and sending a reply during the outage. The browser recovers the stored result and reply and the peer sees one send. Repeat with a conflicting reuse of an ID, an IRC refusal, an indeterminate outcome, an echo, and a channel switch before completion. Use [send outcomes](../Test/stage2_outcomes.py), [crash recovery](../Test/stage2_crash.py) and the independent client. Update browser fixtures that intercept `/send` or `/submission` in this commit.

   **Implemented:** `submission.send` and `submission.get` share the authenticated tab connection, enforce exact conversation ownership and preserve durable attempt identity across disconnects. The browser saves ID/text before sending, recovers only by lookup and keeps uncertain text for an explicit decision. The independent client and reference cover the same operations; browser fixtures hold WSS results rather than HTTPS sends.

2. **Advance channel read positions from visible entries.** Call `Archive::acknowledgeRead` for the authenticated conversation and displayed message. Send the operation only from a visible tab following the live end. Apply its result and subsequent account events monotonically across tabs. A repeated or delayed acknowledgement cannot move a position backward or clear another channel. The public cross-tab scope is never an authority for this write.

   **Verify** with [channel unread](../Test/channel_unread.py) and two tabs. Compare reading in the background, at an older anchor and at the live end. Delay an earlier acknowledgement until after a later one, then reconnect. Lists converge on the saved position. Revoke the session and attempt both send and read operations. Verify the IRC transcript and saved read position do not change. Complete the reference's worked example and run discovery, history, live reply, send lookup, read and resume from the independent client using only the published contract.

## Stage 6. Notify once per new mention

1. **Offer opt-in notifications across open tabs.** Request browser permission from an explicit user action. Use the archived mention identity and exact HTTPS message link. Coordinate tabs in the same browser profile and account scope to check whether a focused tab is displaying the mentioned conversation and to claim each eligible message once. Keep the claim across socket reconnects and tab handover. Establish the starting position when notifications are enabled so opening the mention list does not announce its existing rows. Handle denied or unavailable notifications through the ordinary mention view.

   **Verify** with two tabs and two same-named channels. Check a focused conversation, a background mention, simultaneous deliveries, replay after reconnect and closing the tab that displayed the notification. Count actual notification requests and exercise the click target. Repeat with permission denied, the preference disabled and the session revoked. With all tabs closed, verify IRC collection continues and mentions are available at the next sign-in.

## Release acceptance

Run the [seven product scenarios](product-plan-0.5.md#acceptance-criteria) on one x64 Release build with temporary data, two independent IRC servers, a peer on each, two Chrome tabs and the independent WSS client. Run the affected [integration and browser suites](../README.md#testing) sequentially. Include a compatible 0.4 account and archive with saved history, sends and read positions. The plan uses the existing archive model and requires no database migration.

| Product criterion | Stages | Observable evidence |
| --- | --- | --- |
| 1. Read without polling | 1–4 | Network trace per tab, snapshot-boundary message once, topic and server changes while idle. |
| 2. Recover a conversation | 2, 4 | Three recovered entries, retained draft and passage, continuous collection during a web outage and a gap on the interrupted IRC server. |
| 3. Resolve an interrupted send | 2, 5 | One peer receipt, stored outcome and reply, retained uncertain text without retransmission. |
| 4. Keep views consistent | 2–5 | Held delivery and send result stay in their conversation, and both tabs agree on unread and mention state. |
| 5. End a web session | 1–5 | Idle sockets close on logout and expiry, queued updates stop, commands lose access and both IRC connections keep collecting. |
| 6. Use the API independently | 1–5 | Standalone client transcript covering discovery through recovery, typed errors and a fresh-state response. |
| 7. Notify once | 3, 5, 6 | One notification across tabs and replay, correct message on click, mention still accessible with permission denied. |
