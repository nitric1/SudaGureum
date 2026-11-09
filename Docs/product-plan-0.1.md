# SudaGureum 0.1 product plan

## Product goal

A user runs SudaGureum on their own server, closes the browser, and returns later to read the IRC conversation they missed.

Version 0.1 serves **one user reading one channel on one IRC server**. The server-side IRC client stays in the channel even when the user's PC is off. It archives ordinary channel messages (`PRIVMSG`) received while it is in the channel.

## User scenarios and requirements

| When | Expected behavior |
| --- | --- |
| First setup | The operator sets the IRC host, port, TLS setting, nickname, and channel in a configuration file and prepares one web account. On startup, SudaGureum joins the channel before anyone signs in. It keeps running with standard input closed. |
| While the user is away | Closing the browser or signing out leaves the IRC client connected. For each message, SudaGureum stores the receipt time, sender's nickname, and message text. |
| When the user returns | After signing in, the user sees recent messages in the order they arrived. “Earlier messages” reveals older history. Refreshing shows newly received messages. An empty channel history has an explicit empty state. |
| When IRC disconnects | The user can still read stored history and see that collection has stopped. SudaGureum reconnects and rejoins automatically. It resumes collection on rejoining and marks the gap in the history. Recovery of messages sent during the gap is outside the 0.1 guarantee. |
| After a restart | With the same configuration and data directory, the user can read the existing history. Newly received messages follow the earlier ones. |

The signed-in view shows the channel name, collection status, message list, and controls for reading earlier messages and signing out. Every request that returns history requires authentication. Version 0.1 provides read-only access with manual refresh. Later versions may add replies from the browser, private conversations, a channel or server selector, and live updates.

## Implementation baseline

These observations describe `master` when planning began, before stage 1.

| Area | Existing behavior and work needed for 0.1 |
| --- | --- |
| Startup and IRC | The client registers with the IRC server, joins the channel, answers PING, and emits channel message events. The connection settings are hard-coded, and ending the console input loop shuts down the server. Version 0.1 needs configurable connection settings, unattended operation, and connection recovery. [Application.cpp](../SudaGureum/Application.cpp) · [IrcClient.cpp](../SudaGureum/IrcClient.cpp) · [User.cpp](../SudaGureum/User.cpp) |
| Message archive | At the start of planning, SQLite could store messages and retrieve a channel's history by time range or recent message count. The channel message handler still needed to pass incoming messages to the archive. [User.cpp](../SudaGureum/User.cpp) · [Archive.cpp](../SudaGureum/Archive.cpp) · [DB.cpp](../SudaGureum/DB.cpp) |
| Web access and authentication | HTTPS, WebSocket handling, password verification, and session creation have existing code. The web routes currently return fixed text. Account setup, sign-in, sign-out, and authenticated history access still need to work together. [Application.cpp](../SudaGureum/Application.cpp) · [User.cpp](../SudaGureum/User.cpp) · [Session.cpp](../SudaGureum/Session.cpp) |

## Acceptance criteria

Use a local IRC test server and a separate client to send messages.

1. **Receive messages before the first sign-in.** Start SudaGureum with standard input closed and the browser closed. After it joins the channel, send A and B from the other client. On first sign-in, the page shows A followed by B, each exactly once with its sender and receipt time.
2. **Read messages after an absence and a restart.** Sign out, close the browser, and send C. A direct, unauthenticated history request must reveal no message text. Sign back in and confirm A, B, and C are present. Restart SudaGureum and confirm all three are still available.
3. **Read earlier messages and refresh.** Send more than one page of messages, including messages received in the same second on opposite sides of a page boundary. Read back to the start and check for omissions and duplicates. Send one more message and refresh. It appears exactly once.
4. **Recover the IRC connection.** Disconnect IRC and confirm the web page still shows stored history and the interruption. Restore connectivity and confirm the client rejoins without operator action. Send D after it rejoins. A user who signs in later can see both the gap and D.

## Implementation sequence and next version

First, join the configured channel, receive and store messages with the browser closed, and read them after a restart. Once that path works, add sign-in and web history. The existing SQLite record ID (`Log.idx`) can serve as a page boundary when retrieving earlier messages. Run all acceptance scenarios after adding connection recovery and gap display.

After verifying 0.1, plan **replying to a conversation from the browser**. That plan should define how a sent message appears in history and what the user sees if delivery fails.
