# SudaGureum 0.9 implementation plan

This plan follows the three stages of the [product plan](product-plan-0.9.md). Each stage connects a browser action to the authenticated WSS API and the IRC or archive operation it uses. The [client reference](conversation-api.md) describes the shipped protocol. See [release acceptance](#release-acceptance) for verification results.

## Starting point in 0.8

- `history.js` currently saves the draft, submission ID and revision before calling `submission.send`. `Submission::validText` rejects CTCP delimiters. Both the browser and HTTPS history already render ACTION from archived PRIVMSG text. Preserve the distinction between composer input, validated data and encoded IRC bytes.
- `WebSocketConnection` already checks sessions, owns one account and one selected conversation subscription and supports correlated requests. `User` resolves a saved server to its current IRC worker. `IrcClient::procMessage` handles own NICK, channel TOPIC, role MODE, KICK, NAMES and scoped WHOIS. The browser exposes current roster snapshots and opaque member tokens. Topic state arrives on its own conversation subscription.
- Incoming PRIVMSG to the local nickname already reaches `User::onIrcClientPersonalMessage`, whose body is empty. Other PRIVMSG traffic enters the channel path, including local echoes addressed to a peer. Channel history, collection and sending assume a saved channel and confirmed JOIN. Private traffic needs a recipient classification before channel membership lookup.
- `ArchiveDB` shares indexed history, outgoing reservations, echo matching and submission-change revisions under one SQLite lock. Its keys include the user, stable server name and channel string. `DB.cpp` validates the complete schema, including unexpected objects, before service startup. These constraints drive the Stage 3 storage and upgrade decision.

## S1. Composer commands (R1–R4, R12)

1. **Dispatch and nickname.** Parse only an initial ASCII slash at composer submission. Match command names ASCII case-insensitively, tokenize nickname/mode arguments at spaces and keep the remaining message or reason as one text argument, preserving internal spaces. A leading double slash removes one slash and uses ordinary send. Reject unknown commands and bad arity locally. Keep `submission.send` and HTTPS plain-text semantics literal. Add `irc.nick` with current selected `server`, `generation` and one `nickname`. Resolve the authenticated selection and current ready IRC attempt, recheck at dispatch, and call the worker's nickname operation. Require the connected session to have finished registration and any configured identification/startup sequence. Server-level commands work even when the selected channel has been left. Separate registration fallback for 433/436 from a live nickname refusal. Adopt the new nick only on the server's own NICK event.
2. **Away and control feedback.** Add `irc.away` with the same scope and a `reason` string. Empty encodes parameterless AWAY. Nonempty encodes one trailing reason. Treat 306 and 305 as set/clear confirmations. Keep away and nick changes local to this connection's lifetime. For these and S2 controls, correlate by the existing socket request ID and dispatch on the IRC worker. Allow one outstanding interactive control per IRC connection, return busy without queuing another control on overlap, and complete within eight seconds. Return a confirmed, refused, unavailable/stale or unconfirmed result to the initiating view. Use distinct IRC labels and existing batch correlation where supported. On plain IRC match command-specific evidence, recipient, arguments and active attempt only when attribution is unique. Existing ambiguous send, startup and WHOIS feedback must retain its original meaning. After a timeout with no unambiguous attribution show “unconfirmed”, including for a late reply that might match a later request. A write alone never confirms the operation. Never replay controls on reconnect.
3. **Actions.** Add `submission.action` with the existing channel send parameters. Validate the body as plain user text first. Internally wrap it once as SOH + `ACTION ` + body + SOH and reserve that canonical payload using the existing submission ID and archive path. Only the typed action operation can create the wrapper. The canonical payload distinguishes ordinary text from action for conflict checks, echo reconciliation and archive rendering without a schema change. Keep the original composer input and operation in the tab for draft restoration. Use `submission.get` after reply loss, decode canonical ACTION for recovery display, and never send from recovery. Keep pending plain submissions literal, including slash-prefixed text.

**Validation and lifecycle.** Reuse the single-nick lexical rules in `Whois::validNickname`, applying each command's own framing overhead. Require valid UTF-8 and reject NUL, CR, LF, raw CTCP, target lists, masks and user/server selectors. Check the encoded 512-byte IRC line limit including CRLF and command framing, and account for any tags as required by the existing transport. Validate the WSS operation independently of the browser. Recheck session, view, connection attempt and target at the last dispatch boundary. Clear a draft only if its submitted revision still matches. Retain it on failure or uncertainty. Disable duplicate pending clicks. A stale response cannot clear a newer draft or write into another view.

**Accept S1.** Extend `Test/irc_identity.py`, `Test/submission_wss.py`, the IRC send fixture and browser composer checks. Assert the exact wire parameters, nick refusal followed by a successful send under the original nick, away set/clear, and a saved profile reconnect. Exercise own NICK followed by mention detection, an ACTION at the UTF-8 byte limit and another one byte over, raw delimiter rejection, slash escaping, invalid commands and a newer edit while waiting. Disconnect before the WSS send result, with and without an echo. Verify one reservation, at most one outgoing history row and no retransmit. Exercise literal API submissions and nickname completion.

## S2. Channel and operator actions (R5–R7, R12)

Use the same authenticated control dispatcher for buttons and composer commands. Bind each to the server, selected channel ID, view generation and live join instance. Publish an opaque join token with channel control availability so an old request cannot cross a leave/rejoin, including when the roster is unavailable. For a member operation additionally require the current public roster membership and member token. Resolve names on the IRC worker at dispatch. Keep WHOIS and its in-flight state independent.

| Operation | Browser and command entry points | One permitted IRC operation and confirmation |
| --- | --- | --- |
| `channel.topic` | Edit beside the current topic, prefill visible text, Save, Cancel and explicit Clear. `/topic <text>` sets, bare `/topic` shows the known topic locally. | TOPIC with channel and one trailing parameter. Encode an explicit empty parameter for Clear. Update the display through the existing authoritative topic event. |
| `channel.role` | Member menu offers grant/revoke for voice and op. Resolve the nickname in `/mode <signed-mode> <nick>` against the current roster to the same token. | Allow exactly `+v`, `-v`, `+o`, `-o` supported by the effective PREFIX modes. Emit e.g. `MODE #room +o someone`. The three-argument `IrcClient::mode` contract is channel, signed mode, nickname. Verify serialized order. Apply received MODE through the existing participants and highest-prefix calculation. |
| `channel.invite` | Invite field or `/invite <nick>`. Validate one external nickname. | `INVITE nick #room`. Recognize a matching 341 or attributable refusal. Leave membership changes to a later JOIN. |
| `channel.kick` | Kick in the member menu or `/kick <nick> [reason]`. Show the current target and channel and require confirmation before dispatch. | `KICK #room nick` with one optional trailing reason. Recognize the matching KICK and use the existing self/other removal behavior. |

Use a compact keyboard-operable menu beside WHOIS. Disable member actions when the roster is stale/loading and dismiss a pending confirmation when its member token changes. Topic and Invite need a live join but no complete roster. Do not infer authorization or the complete mode set from the highest displayed symbol, especially on servers without multi-prefix. Let the server enforce policy and display an attributable refusal (e.g. 482). Reject multi-mode changes, alternate channel arguments and extra targets before writing. Do not store control commands in chat history. All listeners can still observe normal IRC changes to their selected channel.

**Accept S2.** Extend `Test/channel_topic.py`, `Test/irc_modes.py`, `Test/members_wss.py` and the Playwright roster fixture. Use two tabs, a renamed/reused nick, a self rejoin, an operator and a non-operator. Verify edit, cancel and empty topic on the wire, all four signed modes (including typed `/mode +o someone`), role fallback, invite accept/refuse, kick with/without reason, cancel and server denial. Hold an action across rename or rejoin and assert zero writes on stale scope. Interleave a plain 403/482 with an unrelated operation, a startup response and chat feedback. Confirm no false success, channel send failure or WHOIS completion. Repeat attribution with labels. Rerun part, roster, startup and WHOIS regressions.

### Topic implementation

The topic display now offers editing, cancellation and explicit clearing through
the same authenticated dispatcher as `/topic`. Live join tokens are published
independently of roster readiness and invalidated on leave, reconnect and rejoin.
Only authoritative IRC topic events change the display. The existing bounded
retired-control evidence and labeled-response proof remain in use.

Windows x64 Release MSBuild and native transport checks passed. The controlled
topic WSS cases passed for plain and labeled replies, refusal, empty text and
old join tokens with and without a roster. Chrome passed two-tab topic edits,
cancel, clear and composer entry. Existing composer, channel-part and submission
regressions passed, including restored ACTION bodies containing U+2028/U+2029.

### Member role implementation

Voice and operator changes are available from the keyboard-operable member menu
and `/mode`. Both use the live join and member token, with worker-side checks at
the final write boundary. PREFIX support is published separately from permission.
Received MODE remains the sole source of role changes and lower-role fallback.

The exact Windows Release build passed plain/labeled WSS and Chrome checks for
all four signed modes, including typed `MODE #send +o Peer` bytes and newer draft
preservation. Refusal and stale-token cases passed. Native transport checks held
a queued role across rename and nickname reuse and observed no write. Existing
roster, topic, bounded paging and plain/labeled WHOIS regressions also passed.

### Control outcome corrections

Plain same-channel control and chat writes are serialized. A unique privilege
refusal belongs to the control; shared absence feedback remains uncertain after
a retired or overlapping control, including after PONG. Two-socket and two-tab
checks distinguish definite control refusal from uncertain chat delivery.

Known role no-ops use authoritative per-mode knowledge, including complete
multi-prefix NAMES and explicit role changes, without inferring lower-role
absence from a single highest prefix. They do not write or retire a control.
MODE 441 matches nickname and channel and remains deliverable after a real PART.
Release/native checks, role WSS/Chrome, topic controls and send-outcome regressions
passed for these corrections.

### Invite implementation

The channel invite field and `/invite` share the live-join dispatcher and accept
one external nickname without requiring a roster. The exact Release build passed
plain/labeled WSS and Chrome flows, matching and wrong-target 341 replies,
invalid targets, refusal, newer draft preservation and no fabricated membership.
The WSS flow also passed with the roster still unavailable.

### Kick implementation

The member menu and `/kick` now share one confirmation for the selected target.
Cancel, rename/reuse and rejoin do not write; a refusal retains the reason.
The controlled WSS and Chrome fixtures cover reasonless and reasoned KICK,
server denial, authoritative removal, self-kick completion and stale dispatch.
Native queued-write coverage repeats the rename/reuse check for MODE and KICK.

### Reply ownership verification

`Test/channel_reply_ownership.py` uses the existing controlled IRC and WSS
fixtures to reproduce active/retired INVITE versus WHOIS 401 ownership, a retired
TOPIC followed by INVITE 443, PART/PING/441 for MODE and KICK with plain and labeled
replies, and split KICK confirmation through ACK or batch end. Its unrelated and
malformed replies pass an IRC fence before checking that no result was delivered.
Native queued-write checks continue to reject stale member and join tokens.
The Release builds from MSBuild and CMake passed the focused reply cases and
Chrome channel controls. WHOIS, topic, MODE, WSS conversations and chat outcome
regressions passed alongside the existing queued-write checks. Tests use local
controlled IRC, isolated data and logs, and the canonical Windows executable
path for both build variants.

## S3. Durable one-to-one conversations (R8-R12)

### Archive model and ownership

Use one typed `Conversation` in `Archive.db`. A channel and a peer both have a server, a display target, a message history, a read boundary and recoverable sends. Sharing these records gives a first private message, an outgoing echo and a read acknowledgement the same transaction and notification rules as channel chat.

| Owner | Durable state and invariants |
| --- | --- |
| Saved server | Keep the existing profile, credentials, startup commands and connection intent. The immutable server key is scoped to the installation's web account. |
| `Conversation` | One archive-wide positive ID, owning account and server key, immutable kind (`channel` or `peer`), display target and monotonic read position. Enforce channel-name uniqueness per account/server using the existing saved channel identity rules. For peers enforce uniqueness on account, server, canonical mapping and folded nickname with a kind-specific unique index. Require mapping and folded nick for every peer. Channel rows have neither. |
| Shared history and sends | Re-key `Log`, `OutgoingSubmission`, `OutgoingEcho` and `SubmissionChange` to the conversation ID. Keep stable message IDs, direction, receive time, bounded history and revision ordering. Index by conversation plus message ID or revision. Scope reservation uniqueness to (conversation, submission ID) and echo matching to conversation, IRC attempt, payload and send order. A stored read position or linked archive message must belong to that conversation. |
| Channel only | Desired membership, saved join key, collection state and gaps reference a channel conversation. Automatic JOIN enumerates only desired channels. Keep live membership, topic, roster, member tokens and WHOIS state on the current IRC attempt. Channel mentions and their notifications select only incoming channel messages. |
| Peer only | The display target is the addressed nickname. The mapping/folded key identifies that address on its server. Sending requires a ready worker, its current mapping and one valid destination. A peer is independent of channel membership. |

Resolve the account from the authenticated session or owning IRC worker. In `Archive`, `User` and the web resolvers, resolve the saved server and conversation under that account before a read or mutation. Require channel kind in channel operations. At the IRC boundary translate the resolved conversation to its actual target spelling. Carry the same conversation ID through send labels, observer registration, read boundaries, submission recovery and browser drafts. Keep the account and server in browser storage keys and start a new namespace for the new archive layout so old drafts cannot bind to reused IDs. Keep raw peer text out of channel views, account broadcasts, mention notifications and wire logs.

Use the worker's `IrcClient::caseMapping` and `ircNicknameKey` at receipt or explicit creation. An absent advertisement on a live attempt uses the existing RFC1459 default. Normalize both strict aliases to one value. An unsupported mapping uses exact UTF-8 spelling and an explicit non-null mapping key. An offline view reopens by saved ID. It cannot infer a fold from a null snapshot. On a mapping change, keep the older history readable and disable sending from that history while its mapping differs. A substantive nick change creates a separate address on first use. A saved history always shows the destination nickname and server.

### Delivery sequence

1. **Use the final archive schema for channel chat.** The first S3 commit creates the entire schema above, including peer identity and all send, echo and revision state needed by later slices. Convert channel seeding, join/leave, restart, archive queries, read/mention snapshots, recovery triggers, server profile lookups, observers and callers in that commit. Keep channel controls on their working S1/S2 paths. From a fresh archive prove join, live chat, an exact history link, read advancement, send recovery and gap handling after reconnect. Exercise the populated pre-S3 schema as a rejection fixture. The remaining slices must work against the archive produced by this commit.
2. **Receive, list and read the first DM.** In `IrcClient::procMessage` give WHOIS, NickServ, reflected credentials and startup traffic first claim throughout the attempt. Cover delayed service replies, per-recipient echoes from multi-target startup commands and a reflected server password when no NickServ password is configured. Before channel lookup, distinguish user-origin PRIVMSG to our confirmed nick, own echo to a validated peer, and channel traffic. Use sender as the peer for incoming messages and recipient for own echoes. Exclude service traffic, self-targets, lists, notices and unsupported CTCP from peer creation. Redact private bodies in both wire-log directions. Pass direction, target and attempt to `User`. Find/create the conversation and insert its first message in one transaction, then wake observers. Show the saved peer, unread count, recent/older history and read acknowledgement through HTTPS/WSS even before a reply composer exists. Make history initialization independent of channel-only DOM elements.
3. **Reply and recover.** Reuse the channel reservation, write outcome, echo and revision path with the resolved conversation. Check readiness at dispatch. Channels require confirmed JOIN. Peers require the matching current mapping and a valid non-self, non-NickServ nick. A matching own echo settles the reservation once. An unmatched eligible own echo is outgoing and does not increment unread. An attributable 401 fails a peer send and 301 is advisory. Commit the log entry, outcome and revision together. A lost reply triggers lookup by destination and ID. Unknown results retain the draft and never trigger a second send. Deliver ordinary reply and `/me` through the saved history.
4. **Open by nickname.** `/query <nick>` finds or creates the conversation on the selected server and opens its history. Opening emits no IRC line. Nick and Away operate on the selected server from this view.
5. **Open from the roster.** The member's Message action resolves the current view, public membership and member token at dispatch, then uses the same find/create operation as Query. A stale row leaves the current selection intact.
6. **Send from another conversation.** `/msg <nick> <text>` resolves the destination and binds the attempt ID and text to it before navigation or clearing the source draft. Send once. Preserve the source draft on resolution failure and recover from interrupted navigation by destination and ID.

### Client interfaces

Keep the existing authenticated socket, request envelopes, operation names, account/conversation subscriptions, bounded batches, backpressure and HTTPS history navigation. For shared history/read/send operations use one decimal-string `conversation` selector and one resolver. Use the same ID in results, positions, submission lookup and `/history?conversation=<id>`. Send channel-specific controls through their existing channel parameters after checking the kind. Update the built-in browser, independent client and reference together for changed fields.

- `catalog.list` and `account.open` expose the owning server's saved conversations with ID, kind and display target. Split the browser list by kind and use the existing account updates for unread and read position. Read the catalog and counts from a consistent archive snapshot. A private receipt publishes only after commit.
- `conversation.open/read` and `submission.send/action/get` share message, read, resume and outcome semantics across kinds. Channel batches include their existing channel state. Peer batches need only history, send availability and submission progress. Keep the common resume machinery and use a zero gap cursor for a peer. Check the conversation on every supplied position, displayed ID or recovery request.
- `peer.ensure` accepts the selected server/generation and one explicit nickname, or the selected channel and current member scope. Return the resolved conversation ID, kind and display nickname. The saved list opens by ID without another nickname lookup.

### Acceptance

| Check | Fixture and pass condition |
| --- | --- |
| S3-A · First receipt and atomicity | Close all tabs. Receive a first DM, restart, sign in and open the peer. Verify sender, text, time, unread count and reply alongside working channel history. Race first receipt with Query and Message. Check one peer and one row per receipt. Force an archive write failure and check that no partial peer/message or success notification appears. |
| S3-B · Send, read and resume | Send the same text to a channel and two peers. Exercise echo before/after write completion, no echo, IRC refusal, lost WSS reply, restart, older pages and catch-up over 50 messages. Assert one outgoing row per accepted attempt, scoped recovery without retransmission, monotonic visible-end reads and correct per-conversation counts. |
| S3-C · Identity and privacy | Use the same nickname on two servers and with two installation accounts. Test equivalent spellings, unknown mapping with case-distinct nicks, a mapping change, null offline mapping, nick reuse and revoked sessions. Try foreign IDs, a peer in a channel control and another conversation's message/read boundary. Verify isolation of results, labels, drafts and notifications. Interleave delayed NickServ and startup replies with a real DM. Only the eligible DM appears in the peer history, and no credentials or private chat bodies appear in ordinary logs. |
| S3-D · Channel regression | On the new schema use the normal browser and independent client to exercise saved profile restart, literal chat and ACTION, topic/role updates, roster/WHOIS, unread mentions, submission feedback and collection gaps. A saved peer must never trigger JOIN, NAMES or topic polling. |

### Startup and operator impact

Keep the existing exact-schema, no-migration policy. A populated 0.8 or S1/S2 archive is incompatible with the first S3 build. In `Test/archive_startup.py` verify the nonzero exit and named offending file before IRC or HTTPS starts, with both databases and their SQLite journal files untouched. Exercise an incompatible account and a malformed archive separately. A compatible `User.db` continues to authenticate the same account.

The [README data instructions](../README.md#data) explain how to retain the old archive and its SQLite sidecars, reuse a compatible account and configure a fresh archive.

On a populated 0.9 fixture, restore a stopped-service backup into a separate data directory. Verify the saved server settings, one channel and one peer history, both read positions and a settled submission. For Windows tests, run both build variants in turn from the checkout's `x64/Release/SudaGureum.exe`. Stop the service before replacing the executable and keep the last tested build in place.

## Release acceptance

Independent review and QA passed R1–R12 on Windows x64 Release builds from MSBuild and CMake. QA ran 25 cases per build using Chrome, an independent WSS client and local IRC peers. The cases exercised both plain IRC and labeled responses.

- Both builds confirmed nickname and away changes, literal slash text and ACTION messages. Topic, voice, operator, invite and kick controls followed server responses. A stale member selection could not confirm a change against a replacement user. [Composer tests](../Test/composer_commands.py) · [Channel controls](../Test/channel_actions.py) · [Member identity](../Test/channel_reply_ownership.py)
- A private message received before sign-in survived restart. `/query`, the roster’s Message action and `/msg` opened the same peer history. After a missing web response, the browser recovered by submission ID, preserved existing drafts and sent no duplicate. QA also verified account and network isolation and checked ordinary logs after plain, labeled and batched private refusals. [Private conversation tests](../Test/peer_conversations.py) · [Refusal privacy](../Test/peer_refusal_privacy.py)
- Starting the service and running account setup both rejected a populated obsolete archive before network activity. Its databases and SQLite sidecars remained byte-identical. Restoring a stopped 0.9 backup into a separate directory preserved channel and peer histories, read positions and saved send results. [Archive rejection tests](../Test/release_upgrade.py) · [Backup and startup instructions](../README.md#data)
