# SudaGureum 0.5 product plan

## Product goal

A user can open a channel, send a message and follow the reply as it arrives. If the browser loses its connection just after the user presses Send, reconnecting recovers the conversation and the recorded send result without transmitting the message a second time.

The built-in web interface becomes the first client of a documented secure WebSocket (WSS) API. A second client must be able to complete the same conversation using the API contract alone. SudaGureum continues to own IRC connections, collection, history and read positions while the browser is closed or signed out.

## Web interface and API scope

| User action | Delivery in 0.5 |
| --- | --- |
| Sign in or out, load a page, follow a message link or browse older history | HTTPS serves the existing entry points and paginated archive. Conversation links identify the server, channel and message across reloads. |
| Open or switch a live conversation | One authenticated WSS connection per open tab carries the selected channel's recent history and subscription, plus account-wide unread, mention and server status updates. Multiple IRC servers share that connection. |
| Follow a conversation | WSS delivers new entries, send outcomes, topic and membership changes, send availability and collection interruptions. The active conversation and the server, unread and mention views update as their data changes. Idle views issue no recurring HTTP update requests. |
| Reply or mark messages as read | The client submits text, checks a previous submission's outcome and advances the channel's read position over WSS. The service publishes the resulting changes to the relevant views. |
| Manage servers and channels | Existing HTTPS forms handle server profiles, connection controls and channel management. Resulting status changes reach open tabs over WSS. |

Server-sent events (SSE) with HTTPS POST would also eliminate periodic reads and provide browser-managed reconnection. WSS fits the intended client API because subscriptions, sends, read acknowledgements and server events all travel over one connection.

The frontend stays bundled in 0.5. A later release can extract its sources and build, and extend the WS API to older-history pagination and server settings. The extracted frontend can still share an origin with SudaGureum, for example by serving the frontend at `/` and routing `/ws` to the service. Independent builds and separate hosting are distinct decisions.

## Conversation contract

- **Identify the conversation.** Publish structured records with stable server, channel and message identifiers. Events describe changes such as a message arriving or a read position advancing. Each client chooses how to display them. An authenticated client can discover available conversations and open one without parsing HTML or inspecting the built-in JavaScript.
- **Correlate requests and outcomes.** Document requests, matching response IDs, unsolicited events, errors and session expiry, with an example from opening a channel through receiving a reply. A submission has a stable ID across reconnects so the client can look up its IRC outcome after losing the response. Receipt of a WS request alone cannot establish that an IRC send succeeded. Apply the [0.2 send outcome rules](product-plan-0.2.md).
- **Join recent history to live updates.** Return recent entries and a position from which subsequent changes can be recovered. A message arriving during the initial read or while switching channels appears once in archive order. A late event for the previous channel cannot overwrite the selected conversation or its draft.
- **Resume from the last applied position.** On reconnect, recover missed entries, pending send outcomes, topic, server status, mentions and read positions. Document which positions to retain and how to request fresh state if a position can no longer be resumed. Retain drafts and scroll position while catching up. If a send outcome is still unknown, show it as unknown, retain the text and let the user decide whether to submit again.
- **Bind access to the web session.** Accept browser subscriptions and commands only with a valid session from an allowed origin. Signing out or reaching session expiry ends delivery and command access on every socket belonging to that session. Keep IRC passwords and channel keys out of events and errors.

## User-visible behavior

The page distinguishes the browser's connection to SudaGureum from SudaGureum's connection to each IRC server. During a web outage, show that live updates are reconnecting and keep the draft editable. After recovery, show how many incoming messages were caught up in the open channel. An IRC outage identifies the affected server and its collection gap. The user can keep exchanging messages on another connected server.

The existing [channel read rules](product-plan-0.3.md) also apply to pushed messages. A visible tab following the latest entry advances the read position. A background tab or a user reading an older passage keeps their place. Other signed-in views receive the updated unread and mention state for the correct conversation, even when two servers have channels with the same name.

Users may opt in to browser notifications for new mentions while SudaGureum is open. Use the [0.4 mention rules](product-plan-0.4.md). Notify when the mentioned conversation is not visible in a focused tab. Show at most one notification per message across tabs in the same browser profile, including after a reconnect. Selecting it opens that exact message in context. With notifications disabled or permission denied, the signed-in mention list remains available. Notifications while all tabs are closed are outside the 0.5 scope.

## Acceptance criteria

Use two local IRC servers with identically named channels, a peer on each, two signed-in browser tabs and a separate API test client.

1. **Read without polling.** Keep a conversation and the unread view idle and observe one WSS connection per tab and no recurring HTTP update requests. Send a message as the peer while the first tab is opening its channel. It appears once in order. Change the topic and the other server's status and observe each change in its own view.
2. **Recover a conversation.** Scroll back, type a draft and disconnect only the browser. Send three messages from the peer while IRC stays connected. Restore the browser connection. The page reports three arrivals, preserves the passage and draft, and shows each message once on catching up. The archive records continuous collection. Then interrupt one IRC server and verify the other still sends and receives.
3. **Resolve an interrupted send.** Let the peer receive a submitted message, then drop WSS before the browser sees the result. Send a reply from the peer. On reconnect the browser finds the saved result by submission ID and displays the reply. The peer receives the submission once. Repeat with an indeterminate IRC outcome and verify that the text remains available and recovery sends nothing.
4. **Keep views consistent.** Switch between the identically named channels while a send result for the first is pending. Verify the draft, result and topic stay with their conversation. Receive a mention in a background channel, then read it in a visible tab. Both tabs update that channel's unread and mention state while preserving the other channel's position.
5. **End a web session.** Sign out in one tab while the other is subscribed. Verify the old connection receives no subsequent private updates and cannot send or mark a message as read. Repeat with session expiry. Messages collected by both IRC connections during sign-out are available after signing in again.
6. **Use the API independently.** Give the test client an authenticated session. Using only the documented contract, discover a channel, open its recent history, receive a live message, reply, acknowledge reading and resume after disconnecting. Exercise the documented error and fresh-state recovery paths. The client completes this without loading an application page.
7. **Notify once.** With notifications enabled and two tabs open, mention the user in a channel that neither tab is actively reading. One notification opens the correct message on the correct server. Reconnect both tabs and verify the same message produces no second notification. Repeat with notifications disabled and find the new mention in the list.

Prioritize authenticated live delivery and recovery first, followed by sending and read acknowledgements, then opt-in notifications. Exercise the independent client alongside each API capability as it becomes available.
