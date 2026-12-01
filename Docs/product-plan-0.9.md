# SudaGureum 0.9 product plan

Version 0.9 lets a signed-in user act on the IRC conversation they are reading. The release has three stages in order. Composer commands establish how an explicit user action reaches IRC. Channel operations apply that path to the selected channel and its live members. Private conversations then extend the existing history and send model to a recipient who may have no channel in common with the user.

## Stage 1. Use commands in the composer

| ID | User action | Acceptance |
| --- | --- | --- |
| R1 | Use `/nick NewNick` on the selected server. | A peer observes the rename. The roster, subsequent sends and nickname mention matching use the confirmed name. A name-in-use refusal retains the old name and the connection. Reconnecting uses the saved profile nickname. |
| R2 | Use `/away Back after lunch` to set the current connection away and bare `/away` to return. | The IRC peer receives the full reason and then a parameterless clear. The initiating view reports the corresponding server replies. The other configured server and future connections keep their own state. |
| R3 | Send `/me waves hello` as an action. | A peer receives one CTCP ACTION. The channel shows one action attributed to the sender in live and reloaded history, with and without an IRC echo. Losing the web reply and reconnecting recovers the original attempt without sending again. |
| R4 | Send ordinary text, including text beginning with a slash. | `//nick Alice` sends the literal message `/nick Alice`. An embedded slash remains text. An unknown leading command, invalid target, missing required argument or oversized line leaves an editable draft and sends nothing. A plain-text API submission sends slash-prefixed chat literally. |

## Stage 2. Operate on the selected channel

| ID | User action | Acceptance |
| --- | --- | --- |
| R5 | Edit or clear the topic from the current topic display. | Submit a topic containing spaces and then explicitly clear it. Two tabs see each confirmed change through the existing topic display. Cancel sends nothing. If the server refuses, its previous topic remains visible and the requester receives feedback. |
| R6 | Grant or revoke voice or operator status from a member's actions or with `/mode +o someone`, `/mode -o someone`, `/mode +v someone` and `/mode -v someone`. | Exercise all four changes. The peer sees the channel, signed mode and one nickname in that order. The roster follows server changes, including fallback to a remaining lower role. A renamed or replaced member cannot receive an operation intended for their former roster row. |
| R7 | Invite one nick to this channel and kick one current member with an optional reason. | The channel offers an invite field for a nickname outside the roster. The member menu offers Kick, shows the channel and nickname for confirmation and sends nothing on cancel. An accepted invite reports the server response. The target disappears on a server kick. A refusal or lost connection produces feedback without a fabricated join or departure. |

Channel controls are usable by keyboard. IRC decides which actions the local user may perform. A displayed prefix is useful context but cannot fully describe a network's permissions. Controls require the appropriate live channel or member scope. The user can still read history after leaving.

## Stage 3. Keep and reply to private conversations

| ID | User action | Acceptance |
| --- | --- | --- |
| R8 | Choose Message on a current member or enter `/query Peer` on that server. | Both open the same saved one-to-one history. Reopening an empty conversation sends no IRC traffic. The member action verifies the selected member is still current. A typed nickname needs no shared channel or WHOIS lookup. |
| R9 | Receive a first private message while every browser tab is closed. | With the service connected to IRC, have a previously unseen peer send a message, restart the service and sign in. The server's private conversation list shows that peer and their unread message. Opening it shows the correct sender, body and time. Reading it leaves channel unread counts and mentions unchanged. |
| R10 | Reply from that history or send `/msg Peer hello there` from another conversation on the same server. | The peer receives exactly one message. The user sees the outgoing entry and a later reply together in the peer history. The source channel contains neither. A dropped web reply, IRC refusal, peer nick change or server outage leaves a recoverable outcome or editable text. History remains readable while disconnected. |
| R11 | Use the same nickname on two networks, or use different signed-in accounts. | Each account and server has its own peer list, history, drafts, read positions and pending attempts. A peer history is addressed to a nickname. A change of nick does not silently redirect an open reply or merge the two histories. The view identifies the network and destination nick, including after reconnect. |

## Release scope and archive format

- **R12.** On a fresh 0.9 archive, use channel and private conversations on the same saved server. Open an exact channel message link, send and recover a message, advance its read position and check a channel mention while a DM arrives. The DM appears in its own history and unread count. Channel membership, topic, roster, WHOIS and collection gaps remain channel features.
- The first Stage 3 build introduces a new `Archive.db` schema for both kinds of conversation. With an incompatible existing archive, startup identifies the file and exits before modifying either database or connecting to IRC. To adopt the new format, stop the service, retain the old archive and its SQLite journal files, keep the compatible `User.db` and start with a fresh archive. The configured first server and channel are seeded again. Prior history, saved settings for additional servers, channel choices and pending sends remain in the retained archive. There is no automatic migration.
- Collection while the browser is closed requires a running, connected IRC service. Search, network/channel discovery, directories, arbitrary IRC commands, additional moderation modes, server-side offline replay and closed-browser notifications are outside the release.

The [implementation plan](implementation-plan-0.9.md) defines the shared archive, delivery sequence and release checks.
