# SudaGureum 0.4 product plan

## Product goal

A user can stay connected to several IRC servers at once and manage each connection from the browser. On returning to SudaGureum, the user can see which channels have unread messages across all servers, find messages that mention them, and reply in the right conversation. Closing the browser or signing out leaves collection running on each connected server.

## Server setup and startup

On first use with a fresh archive, the existing [configuration file](../SudaGureum.conf.example) supplies the first server for the configured user. Use `irc_server_name` as its initial display name, connect with the configured host, port, TLS settings, registration timeout and nickname, and join `irc_channel`. An existing 0.3 configuration file works as written.

The configuration file seeds that server once. Subsequent starts with the same compatible archive restore the saved servers, connection settings and channel choices. For example, if the user renames the first server, stops it or leaves its initial channel from the web, restarting preserves those choices. The application can start with every saved server stopped, and the user can still sign in, read history and connect a server.

Before opening an IRC connection or the HTTPS listener, check each existing application database (`User.db` and `Archive.db`) against its expected schema. A mismatch stops startup with a nonzero exit and an error identifying the file. Leave the databases untouched. Version 0.4 performs no database migration or import. An operator who moves an incompatible archive and its SQLite sidecar files aside can start with a fresh archive and keep a compatible web account.

## User scenarios and requirements

| When | Expected behavior |
| --- | --- |
| Adding or editing a server | From the signed-in server list, the user can add a server, choose its display name, host, port, TLS setting and preferred nickname, and connect when ready. The user can edit the saved profile and retry a failed connection from the same page. The page makes clear when changed connection settings take effect. Renaming a server takes effect immediately. |
| Connecting, stopping and resuming | Connect records the choice to stay connected across unexpected interruptions and application restarts. Stop cancels pending retries and keeps the server stopped across restarts. Its channels and history remain readable. Connecting it again restores the channels the user chose to stay in, including keyed channels. Repeated clicks produce a single connection attempt at a time per server. |
| Diagnosing a connection | Each server shows whether it is stopped, connecting, connected, waiting to retry or needs attention. A failure identifies the server and gives a reason the user can act on, such as a TLS certificate error or nickname refusal. The user can retry that server while continuing to read and send on another. Only the affected server's channels record a collection gap. |
| Keeping conversations distinct | The channel list, history and composer identify both server and channel, including when two servers have a channel named `#dev`. The [0.3 channel behaviors](product-plan-0.3.md) apply on each server. Membership, keys, topics, drafts, send results, history and read progress belong to the selected conversation. Renaming a server or changing its host to another endpoint of the same IRC network preserves its conversations and links. Adding a separate server gives it its own history. |
| Catching up across servers | One view lists all channels with unread messages, with the server name and unread count on each row. Opening the list leaves read positions intact. Following the latest messages in one channel updates that channel across browser tabs. A stopped server's unread conversations remain available until read. |
| Finding mentions | A cross-server view lists unread incoming messages that mention the user's nickname. Each entry identifies the server, channel and sender and opens the message in context. Match the nickname in use on that connection when the message arrived, using its IRC case mapping and whole nicknames. A nickname change affects future messages. Mention entries follow the channel's read position, so the same message needs to be caught up on only once. |

Server profiles, connection diagnostics, unread and mention views, and all channel and connection controls require a valid web session. Channel keys stay out of web responses, diagnostics and history.

A new channel JOIN may omit its target only when the account has exactly one saved server. With multiple saved servers, select the target explicitly, even if only one is connected.

## Acceptance criteria

Use two independent local IRC servers, a peer on each, and two browser tabs signed in to the same account.

1. **Start from the configuration file.** Use an existing 0.3 configuration with a fresh archive and a compatible account. Observe one connection and a join to the configured channel. Add the second server from the web and connect it. Rename the first server, leave its initial channel, stop both servers and restart. Both profiles remain visible, neither connects, and the initial channel stays left when the first server is connected again.
2. **Reject an incompatible database.** Run separate startup attempts with an incompatible archive and an incompatible account database. In each case verify the nonzero exit, the path in the error, unchanged database contents, and no IRC connection or HTTPS listener. With the incompatible archive moved aside, verify fresh configuration-based startup and sign-in with the compatible account.
3. **Route by server and channel.** Join `#dev` on both servers. Leave a draft on A, send on B, and switch to A before B's result arrives. Verify the draft stays on A, only the peer on B receives the send, and its result and history appear on B. Rename B and change its host to another endpoint of the same network. Reconnect and open its original conversation link to verify the history and read position.
4. **Recover one connection.** Interrupt A while exchanging messages on B. Verify that B keeps sending and collecting and that only A's channels show an interruption. Stop A during a retry and restart the application. B reconnects and A stays stopped. Connect A, observe its saved keyed channel rejoin, then exercise a TLS or nickname refusal on A. Verify that the page identifies the cause and that correcting A's settings and retrying restores it.
5. **Catch up from one list.** With the browser closed, receive two messages in A's `#dev` and three in B's `#dev`. Open the unread view and verify two separately labeled rows with counts of two and three. Stop B and open its latest history. Its row clears in both tabs, its messages remain readable, and A still shows two unread.
6. **Find the right mentions.** Use different nicknames on A and B. Address each nickname on its own server, then use A's nickname on B and embed B's nickname in a longer word. Only the first two messages appear in the mention view. Change the nickname on A and address its new nickname. Verify that both of A's mentions remain discoverable until read, that each link opens the right message, and that catching up on A leaves B's mention unread.
7. **Keep collection independent of the web session.** Sign out from one tab. Verify the expired session in the other tab cannot read profiles, history or mentions, edit a profile, connect or stop a server, or send a message. Receive a message on each connected server while signed out and verify both are available in their respective conversations after sign-in.
