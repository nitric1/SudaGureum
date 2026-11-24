# SudaGureum 0.2 implementation plan

Implement the [0.2 product plan](product-plan-0.2.md) in three stages. First deliver a browser reply that can be found again in history. Then handle interruptions and IRC rejections. Finally, let the reader follow the conversation without refreshing or losing their place.

## Version 0.1 baseline

- In 0.1, [Application.cpp](../SudaGureum/Application.cpp) authenticated history requests, selected the configured channel, and rendered recent and earlier pages. Its content security policy disabled scripts and browser connections. Version 0.2 serves the history script from the application and allows same-origin requests on the signed-in page. Private responses remain non-cacheable.
- [IrcClient.cpp](../SudaGureum/IrcClient.cpp) could encode and queue a channel `PRIVMSG`. Its write callback knew the connection attempt and byte count. Browser submissions needed a result from that write. [User.cpp](../SudaGureum/User.cpp) tracked confirmed membership and archived incoming channel messages. Membership, the current nickname and write completion stay on the IRC execution path.
- [Archive.h](../SudaGureum/Archive.h) exposed recent and earlier reads and returned a stored ID on insertion. Version 0.2 extends the [archive schema](../SudaGureum/DB.cpp) additively to preserve existing message IDs, pagination and collection gap anchors.

Each numbered item is a candidate feature commit. Include the calling route or screen and its tests in the same commit. Build from the staged sources and run the item's checks before committing, following the [contributor guidelines](../AGENTS.md). Use a temporary data directory and the existing local IRC and HTTPS fixtures throughout.

## Stage 1. Send from the history page

1. **Submit one ordinary channel message.** Add a channel-labelled composer to the authenticated history page and an authenticated, CSRF-protected POST handler. Derive the account and target from the session and configuration. Accept one nonempty line of UTF-8 text, reject protocol delimiters and CTCP framing, and check the encoded IRC line length including command, target and line ending. Show validation errors beside the draft. On the IRC execution path, recheck the connection attempt and confirmed own JOIN before writing. Attach the submission to that write through completion. A request can return a pending result while the browser reads its status.

   Give each intentional submission a unique ID. Reserve it in the archive before dispatch and enforce uniqueness per account and destination. Duplicate requests for the same submission return its current result. Reject reuse with different text. Provide a session-protected status read so the composer can follow a pending result. On a complete write, commit the outgoing history row and its submission result together, with the nickname used and one archive ID. Keep an unfinished reservation recoverable as unknown after a crash. Refreshes and status reads must never dispatch a write.

   **Verify** with the app and a separate IRC client. Double-click and send two concurrent copies of the same POST. Expect one wire message and one history row after refresh, sign-in and restart. Two deliberate sends with identical text must produce two messages. Test changed nicknames, a multibyte payload at and over the byte limit, invalid input, forged or expired sessions, and a request made before own JOIN. Rejected requests must produce no wire message.

2. **Reconcile the server's own-message echo.** Route an incoming echo through the outgoing submission path before ordinary archive insertion. Match within the same connection attempt and configured channel using the client's own IRC identity, send order and payload. Consume each match once. Keep other users' messages and distinct intentional sends with identical text. Handle an echo observed before the local completion callback as well as one observed afterward. Preserve archive order when a peer replies immediately.

   **Verify** the A/B exchange from product criterion 1 with echo enabled and disabled. Interleave two identical intentional sends and a peer message with the same text. Compare the peer's transcript, the browser and the reopened archive. Exercise reconnect and nickname changes so stale callbacks cannot claim a new submission.

### Stage 1 completion

The [submission test](../Test/stage1_send.py) compares the independent IRC peer's transcript with the stored submission result and history. It covers duplicate requests, intentional repeats, sign-in and CSRF checks, confirmed channel entry, UTF-8 byte limits and recovery of an unfinished reservation after restart. The [echo test](../Test/stage1_echo.py) checks immediate and delayed echoes, identical text from different senders, nickname changes and reconnection. The [transport test](../Test/irc_send.cpp) forces a read to complete before its corresponding write callback and checks archive order when the write completes, returns short, or belongs to an earlier connection.

In Chrome, a signed-in user sent A, a separate IRC client replied with B, and refreshing history showed A followed by B once each. The same rows survived sign-out, sign-in and process restart with server echo both enabled and disabled. An oversized UTF-8 draft remained editable. Signing out in another tab prevented the old tab from sending its draft. Automatic display of incoming replies is scheduled for stage 3.

## Stage 2. Explain failures and recover the draft

1. **Keep drafts usable during an outage.** Show send availability separately from stored history, using the active connection's confirmed channel membership. Refresh availability while the page is open, including when the archive receives no messages. Keep the composer editable while waiting for JOIN, after a KICK or PART, and during reconnect. Recheck membership before dispatching a queued write. A queued message known never to have started can be marked failed. Clear the submitted draft only on success and only if the user has not since edited it.

   **Verify** product criterion 2 through disconnect, a held JOIN, and re-entry. History stays readable, the draft survives, and re-entry alone sends nothing. Also remove membership between POST acceptance and writing, then submit explicitly after rejoin.

2. **Report rejections and uncertain outcomes.** Extend the submission status read to report later IRC feedback. Carry relevant error parameters through the existing server-message handler so a channel rejection can update the submission and its history presentation even after a complete local write. Use a server-provided correlation identifier when available. For plain IRC, serialize sends awaiting attribution on the channel and delimit each response window with a matching IRC PING/PONG. Bound the wait and expire its tracking state on timeout or disconnect. A PONG only marks progress on the connection. Treat ambiguous or unattributable errors as channel feedback and preserve uncertainty for affected sends. Retain rejected text for editing. A partial write, a disconnect with an outstanding write, or loss of the final archive transaction must never trigger an automatic retry.

   If the browser loses the POST response, retain the submitted text and ID and query the result on reconnect. Display **Send outcome unknown** while the outcome cannot be established. An explicit retry creates a new submission. Recover interrupted reservations without replaying them on startup. Keep failed and uncertain attempts distinguishable from ordinary sent history, including on a later read.

   **Verify** criteria 2 and 3 with an explicit channel rejection, a delayed rejection, an interrupted write, a lost HTTPS response after a successful send, and a process stop between write and archive commit. In each case check the displayed state, the recoverable text and the number of writes at the IRC fixture. A status read from a signed-out tab must reveal no submission data.

### Stage 2 completion

The [availability test](../Test/stage2_availability.py) checks the client's own JOIN, loss of channel membership, and re-entry. In Chrome, the history stayed readable and the composer stayed editable through a transport outage, a held JOIN, a KICK and a PART. Rejoining enabled Send. Only clicking it transmitted the draft.

The [outcome tests](../Test/stage2_outcomes.py) exercise channel rejections on plain IRC and on servers that negotiate [labeled responses](https://ircv3.net/specs/extensions/labeled-response). A rejection can revise an earlier write in history. Retrying the same text after a rejection produced one peer receipt and one successful history entry alongside the failed attempt. In Chrome, rejecting one submission left the user's newer draft intact. When a successful POST lost its HTTPS response, reloading the page recovered the result by submission ID. When the request never reached the server, the browser kept the text until the user chose to retry.

The [crash test](../Test/stage2_crash.py) terminates the sending process as soon as a separate IRC peer receives the message. It checks that the final archive transaction did not commit. After restart, signed-in history shows the uncertain outcome and the user can recover the original text. The IRC fixture sees no second transmission.

## Stage 3. Follow new messages without moving the reader

1. **Append new history and catch up after a browser outage.** Add an authenticated HTTPS read for a bounded page of messages strictly after an archive ID, in ascending ID order. Apply the same account, server, channel and message-type filters as the existing history reads. Use short polling on the signed-in page, with one request in flight and bounded backoff after browser network failures. Include current send availability, collection changes and revisions to visible send outcomes even when no new message ID is allocated. Reuse this poll for the stage 2 status display.

   Seed the latest page's cursor from the rendered snapshot, with zero for empty history. Carry 64-bit IDs as decimal strings in the browser. Advance only after successfully applying a page, deduplicate by archive ID, and drain additional pages before waiting for the next poll. Preserve the draft, focus, existing message formatting and interruption links. Stop polling and sending on session expiry or sign-out. Keep the manual history links working.

   **Verify** criteria 1, 4 and 5. Receive messages during the initial page load, while a poll is in flight, and during a browser outage lasting more than one page. Use same-second messages, sparse IDs above JavaScript's safe integer range, empty history, and text containing HTML characters. Confirm ordered catch-up, draft preservation and rejection of both reads and writes from a signed-out tab.

2. **Hold reading position and count arrivals.** Follow the latest message only while the reader is at the live end. On scroll-up or on an earlier page, preserve the visible passage and offer a “New messages” control. For an earlier page, capture the channel's latest archive ID when opening the page and count subsequent matching arrivals from that point. Previously archived messages between the older page and the live end do not count. Compute the count from matching records, since archive IDs can be sparse. Activating the control returns to the live end, preserves the draft and resumes following.

   **Verify** criterion 4 in a browser from both a scrolled-up latest page and a paginated earlier page. Receive three messages across multiple polls, including a repeated poll response. Confirm the count is three, the same passage remains visible, and selecting the control shows the latest conversation with each arrival present once.

### Stage 3 completion

The latest history page reads messages after its last displayed archive ID. An earlier page starts counting at the channel's latest ID when the page opens. Send outcomes and collection interruptions have independent cursors so a rejection or rejoin can update the page between messages. The [live history tests](../Test/stage3_live.py) cover paged recovery for all three cursors, sparse IDs above the JavaScript integer precision limit, and session revocation.

In Chrome, both a scrolled-up latest page and an earlier page held the same passage within two pixels while the peer sent three messages across multiple polls. Repeating one response left the count at three. Selecting **New messages** displayed all three once in order. After a browser outage, the page caught up on 107 messages with the draft text and keyboard focus intact.

## Release acceptance

Run all five [product acceptance criteria](product-plan-0.2.md#acceptance-criteria) on one Release build with a browser, a local IRC server and a separate client. Observe the peer's transcript as well as the web page and reopened archive. Repeat the exchange using an existing 0.1 database containing earlier pages and collection gaps. Run the [existing integration suites](../README.md#testing), particularly authentication, archive pagination, nickname and membership changes, reconnect, gap display and HTTP connection handling. Record browser observations separately from fixture results for transport failures.

The [browser acceptance suite](../Test/stage3_browser.py) exercised all five criteria on one x64 Release build. It ran the exchange on an empty archive without IRC echo and on a 0.1-format fixture with echo, 225 prior messages and a closed collection gap. In both runs the peer received the browser submission once, the reply appeared without a refresh, and both entries survived sign-in and process restart. The legacy gap link still opened its original message. The browser also recovered a lost POST response without retransmission and stopped reading and sending when a second tab signed out. The [process interruption test](../Test/stage2_crash.py) covers the separate case where the peer received a message before the archive transaction committed.

All 22 command-line integration suites listed in the [testing instructions](../README.md#testing) passed with the same Release configuration. The application also built in x64 Debug.
