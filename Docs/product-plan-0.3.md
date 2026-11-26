# SudaGureum 0.3 product plan

## Product goal

A signed-in user can join several channels on one IRC server, move between their conversations, and leave a channel while keeping its history. SudaGureum continues to collect messages in every joined channel while the browser is closed. When the user returns, the channel list shows where there are messages to catch up on.

The [0.2 product plan](product-plan-0.2.md) defines live history, message submission, and recovery from failed or uncertain sends. In 0.3 these behaviors apply independently to each channel.

## User scenarios and requirements

| When | Expected behavior |
| --- | --- |
| Joining from the web | The user enters a channel name and, if needed, a channel key. The list shows “Joining” until IRC confirms the user's membership. A refusal shows the reason for that channel, such as an invitation requirement or an incorrect key, and lets the user try again. Repeated clicks and spellings that the server treats as equivalent lead to one membership and one history. |
| Switching conversations | The selected channel's name, topic, history, collection status, and composer appear together. Switching preserves each channel's draft in the open browser tab. A pending send, its eventual result, and any text recovered for retry stay with the channel where the user submitted it. Live arrivals in other channels update their counts without moving the current conversation. |
| Leaving and returning | The user can leave a channel from the web. Sending stops as soon as the user requests departure. The page shows “Leaving” while IRC confirmation is pending. After departure the channel remains available in the list with readable history and a Rejoin control. History identifies when the user left and when collection resumed. Leaving the last channel still leaves the list and Join control available. |
| Recovering membership | After an IRC reconnect or application restart, SudaGureum attempts to rejoin the channels the user chose to stay in, including keyed channels. A deliberate leave cancels pending join attempts and survives a disconnect during departure. An unexpected loss of membership, such as a kick, retains the existing recovery behavior and marks a collection gap for the affected channel. The composer becomes available once IRC confirms membership. |
| Catching up | Each channel shows the number of incoming conversation messages since the user last read its latest entry. A visible tab following the latest entries marks them read as they appear. Viewing the list, opening an older page, or receiving updates in a background tab preserves the unread count. The user's own messages, collection markers, and topic changes do not increase it. Read progress survives sign-out and restart and is shared across the user's tabs. |
| Reading the channel topic | On joining, the selected channel shows the topic supplied by IRC, including an explicit empty state when IRC confirms there is no topic. A topic change or removal updates the open view. While waiting for fresh topic information after a disconnect or departure, any retained topic is labeled as last known. |

### Archive startup and access

When `Archive.db` is absent, SudaGureum creates a fresh archive and uses the configured `irc_channel` as the initial channel to join. On restart with a compatible archive, it loads the saved channel choices, even if the user has left every channel.

If an existing archive has an incompatible table schema, startup stops before IRC or HTTPS starts. The startup error identifies the archive path and explains that moving the file aside allows a fresh start. The application leaves that file untouched. Version 0.3 does not migrate earlier archives or require their history to be imported. The operator can keep the existing web account in `User.db` when starting with a fresh archive.

Channel names, topics, counts, history, and membership controls require a valid web session. A sign-out leaves server-side collection running. Channel keys used for automatic rejoin are private and must stay out of conversation history, web responses, and logs.

## Acceptance criteria

Use a local IRC test server, a second IRC client in both test channels, and a browser signed in to SudaGureum.

1. **Switch and send.** Join `#dev` and `#help`. Write a draft in `#dev`, switch to `#help`, and send a reply. Switch back before the send result arrives. The second client sees the reply once in `#help`; the draft in `#dev` is intact. Leave `#help` and send a message to `#dev` from the second client. It appears live, and the reply in `#help` remains readable.
2. **Handle join failures.** Keep `#dev` open while attempting to join a keyed channel with an incorrect key and an invite-only channel without an invitation. Each failure identifies the affected channel and reason. Retry the keyed channel with the correct key and delay confirmation. Repeated clicks produce one join attempt, and sending becomes available only on confirmation. Opening the channel under an equivalent spelling shows the same conversation.
3. **Resume the chosen channels.** Stay in a keyed channel, request departure from another channel, and interrupt IRC before its PART confirmation. Reconnect, then restart with the same data directory. The keyed channel rejoins and the deliberately left channel stays left. Rejoin it from its archived view and verify that new messages follow the marked absence. Force a kick and verify that membership recovery and the collection gap apply only to that channel.
4. **Count unread messages.** While reading `#dev`, receive three messages in `#help`, change its topic, and send one more message there while the browser is closed. On return the count is four. Open an older page of `#help` and receive a fifth message. The passage stays in place and the count becomes five. Go to the latest entry and check that the count clears in both browser tabs and stays cleared after restart.
5. **Follow the topic.** Give the two channels distinct topics. Switch between them, then change and clear the selected channel's topic from the second client. Verify that the displayed topic follows each change. Change the topic while SudaGureum is disconnected and verify that the new value appears after rejoin.
6. **Check archive compatibility and leave the last channel.** Start with an incompatible archive and verify a nonzero exit, an error identifying the file, no IRC connection or HTTPS listener, and an untouched archive. Move the archive aside and restart. Sign in with the existing account and verify that the configured channel joins with empty history. Receive a message, leave the channel, and restart with the same compatible archive. The joined list stays empty, Join is available, and the archived channel opens with that message and can be rejoined.
7. **Enforce sign-in.** Sign out with another tab open. Requests from the old session cannot read channel data or cause IRC JOIN, PART, or message submission. Send messages to two joined channels from the second client while signed out. Both appear in their respective histories after sign-in.
