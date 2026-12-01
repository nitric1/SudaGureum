# SudaGureum 0.8 implementation plan

The four stages implement the [0.8 product plan](product-plan-0.8.md) through the browser and IRC connection. R5 applies to every stage. See [release acceptance](#release-acceptance) for the final results.

## S1 · Show the live roster and count (R1, R5)

- **IRC.** Extend `IrcClient::procMessage` and its per-channel participants on the IRC worker. Own `JOIN` starts a roster for that IRC attempt and membership. Validate and accumulate `353` replies until the matching `366`. Use the server's `CASEMAPPING` from `sameChannel` for nickname keys, deduplication and lookup. If the mapping changes mid-connection, invalidate old cursors and rebuild nickname keys. Resynchronize when the new mapping makes existing identities ambiguous. Keep display spelling and count the local user once. Reconcile intervening `JOIN`, `PART`, `KICK`, `NICK` and `QUIT` in wire order so a later chunk cannot restore a departed nick. Apply `NICK` and `QUIT` across joined channels. Keep the existing `366` topic fallback and omit raw NAMES lists in `messageForLog`.
- **Lifecycle.** Begin with loading and a null count. Publish a complete snapshot once synchronized, then update it on membership changes. Clear on deliberate leave, self-part or kick, connection stop or loss, and start fresh on rejoin. Reuse the IRC attempt and membership guard used by `User::onIrcClientChannelTopic`. Bound each roster to 50,000 members and 8 MiB, including any changes buffered during initial assembly. Allow 15 seconds for the initial list. On overflow or timeout clear partial data and show the roster as unavailable while history and sending continue. Discard retired NAMES replies. If an unfinished unlabeled stream overlaps a same-channel rejoin, wait for an unambiguous end before opening a fresh query, use a separately labeled NAMES query, or wait for a fresh connection when attribution remains ambiguous.
- **Publication and browser.** In `User`, resolve changes through the owning client's saved catalog and publish immutable state keyed by server key and channel ID. Check `Joined`, the active client and membership under `collectionStateLock_`. Follow the scoped observer and coalesced strand wake-up pattern in `Archive::observe` and `WebSocketConnection`. Keep roster data and observers in `User` memory and call observers outside state locks. In `history.mustache`, `history.js` and `history.css`, show the list, count and status for the selected channel. Use `live.js` on the existing socket, render nicknames as text and clear the list on view or socket replacement. Keep the list scrollable and bound DOM rendering batches.
- **Accept.** Extend the local peers in `Test/irc_membership.py` and `Test/conversation_wss.py` with split and duplicate NAMES, malformed rows, intervening membership events, case-equivalent and case-distinct nicks, cross-channel QUIT, self-kick, local leave, reconnect and stale replies. Change CASEMAPPING mid-connection and exceed the roster bounds. Exercise a roster spanning multiple pages while chat continues. Use the Playwright harness in `Test/stage3_browser.py` to verify the visible count and list through these transitions. Rerun `Test/channel_part.py`, `Test/channel_topic.py` and `Test/stage5_reconnect.py` for affected behavior.

### S1 implementation evidence

The live name/count path is implemented. The [client reference](conversation-api.md#live-members)
defines scoped pages, single-use cursors, mapping and availability generations,
retirement rules and the browser hooks for later stages. Initial NICK changes
are indexed within the assembly budget and trigger a fresh query only when
either folded endpoint belongs to that channel's names or explicit membership/
role events. Later chunks still establish previously unseen members. Unrelated
NICK events leave the original assembly and its terminator intact. Related
ambiguous renames drain the old assembly before a fresh NAMES query. Ambiguous
unlabeled streams remain unavailable until reconnect. The roster uses the existing database schema.

Windows x64 Release MSBuild and CMake builds passed. Local acceptance passed
`irc_membership.py`, `conversation_wss.py`, the controlled IRC and WSS checks,
native template checks and all six Chrome modes in `stage3_browser.py`. The
browser checks include chat during large paging, a newer pending revision,
scope loss during off-DOM rendering, bounded retries and storage exclusion.
Same-membership availability loss during rendering uses controlled browser
delivery replay; actual IRC count, byte and buffered-change overflow is covered
by the WSS fixture. Windows fixture shutdown used Ctrl+Break.

Affected regressions passed: `channel_part.py`, `channel_topic.py`,
`stage5_reconnect.py`, `http_connections.py`, `web_templates.py`, `read_wss.py`
(including the independent API worked example), `account_wss.py`,
`submission_wss.py`, `irc_modes.py` and `archive_startup.py`.

## S2 · Display channel role prefixes (R2, R5)

- Preserve the order and symbols of `005 PREFIX` with mode-keyed role sets. The current `NicknamePrefixMap` loses advertised order and `Participant::modes_` only represents five roles. Keep the existing default order and symbols when `PREFIX` is absent, handle invalid advertisements safely and reset per attempt. Reuse `CHANMODES` parameter consumption in `procMessage` for mixed mode strings. Merge known roles from NAMES and apply intervening `MODE` changes in wire order. Request `multi-prefix` when offered, independently of the existing `batch` and `labeled-response` pair. Display the highest known role from the member page's optional `prefix` field, keeping the nickname separate. [IRCv3 multi-prefix](https://ircv3.net/specs/extensions/multi-prefix)
- **Accept.** Extend `Test/irc_modes.py` and the roster checks with reordered or custom roles, combined plus and minus modes with unrelated mode parameters, promotion, fallback to a lower role and removal of the last role. Check servers with default prefixes and without `multi-prefix`. Assert a role-only change keeps count and nickname stable. Rerun `Test/submission_wss.py` for send label and batch handling.

## S3 · Complete nicknames in the composer (R3, R5)

- Use the synchronized roster and its case mapping in `history.js`. On `Tab` at the end of a partial nickname, complete a unique match or open a keyboard chooser for multiple matches. Use arrow keys and Enter to choose, Escape to dismiss, and Tab to leave the chooser. With no eligible fragment or match, preserve ordinary Tab navigation. Leave Shift+Tab and IME composition keystrokes alone. On confirmation replace only the fragment with the unprefixed nickname and save through the existing draft input path. Dismiss on stale membership or roster replacement. Keep chooser state in memory.
- **Accept.** Exercise two matches, both keyboard choices, case folding, no match, dismissal, composition, normal focus navigation and a caret between text segments in Playwright. Check exact draft and caret positions, reconnect recovery through `sessionStorage` and zero IRC sends from completion. Rerun the composer submission and scroll checks in `Test/stage3_browser.py`.

## S4 · Look up a selected member privately (R4, R5)

- **Request.** Add a WHOIS action to each live row and `members.whois` to `WebSocketConnection`. Use the existing request ID and an opaque member token that changes on rename or replacement. Bind the request to the socket, session, selected conversation generation, IRC attempt, membership and member token. Revalidate at IRC dispatch and before WSS delivery. Build one native `WHOIS` from the current server spelling after validating a single UTF-8 nick and the IRC byte limit. Reject delimiters, wildcards, lists and server selectors. Allow one outstanding lookup per socket and per IRC connection, with no waiting queue, a one-second minimum interval on each and an eight-second deadline from request acceptance. Clear the browser result on member or channel selection changes, rename, departure, logout or disconnect. Require a new action after reconnect.
- **Replies.** Reuse `IrcParser` message tags and `IrcClient::procMessage` label and BATCH extraction. Use a unique WHOIS label distinct from send labels and require an exact label or batch match, recipient and folded nick. On unlabeled connections, allow one unambiguous stream for the expected nick. Refuse a lookup with an overlapping startup query and preserve unrelated generic errors. Use `311` for identity, `312` for server, `330` for account and `301` for the away message when supplied. Omit missing optional fields. Complete on `318` with a valid identity, or report an attributable `401` as not found. Bound replies to 32 lines, 8 KiB of reply data and 8 KiB of serialized result, with fixed errors for refusal, timeout and overflow. Any unlabeled request ended before `318` retains only a drain marker until that terminator or connection close. Block same-nick retries while it drains, including after nickname reuse. Cap markers at 32 per attempt and refuse new unlabeled queries at capacity. Ignore stale labels and unmatched replies. [IRC numerics](https://www.rfc-editor.org/rfc/rfc2812.html), [IRCv3 labeled responses](https://ircv3.net/specs/extensions/labeled-response)
- **Privacy.** Route matched replies before `messageForLog`, submission attribution and `onServerMessage`. Redact outgoing WHOIS targets and incoming WHOIS details, including late or unsolicited replies. Return structured text only to the requesting socket. Drop queued private output on scope loss and check the scope again in the browser. Keep lookup data out of `Archive`, browser storage and account broadcasts.
- **Accept.** Use scripted WSS and IRC peers to exercise labeled batches and unlabeled replies, account and away fields present or omitted, unknown nick, silence, oversized output, repeated clicks, unrelated server messages and overlapping startup queries. Time out or cancel a request, attempt a same-nick retry, inject the old reply before and after rejoin, and check both successful drain-and-retry and disconnect reset. Test nick reuse, delayed dispatch and session expiry or revocation with another tab, account and server open. Verify only the initiating view gets the result, and inspect logs, database rows and browser storage for absence of fixture lookup details. Rerun `Test/nickserv.py`, `Test/startup_commands.py`, `Test/account_wss.py` and `Test/submission_wss.py`.

### Implementation record

Implemented the private lookup through the normal member row action and
members.whois operation. Opaque member tokens distinguish rename/replacement;
public roster generations stay separate from IRC join IDs. Native dispatch,
queued WSS output and the browser revalidate the request scope. Plain retired
streams retain bounded old/current case aliases, and same-target startup feedback
remains separate from WHOIS attribution. Provisional same-token refresh preserves
details while withholding a new result until confirmation.

Windows x64 Release MSBuild and CMake builds passed from the integrated sources.
WhoisCheck, controlled WhoisIrc, WebSocketCheck and WebTemplatesCheck passed.
The normal WHOIS WSS/Chrome suite passed for labelled/plain replies, bounds,
timeout/drain/retry, startup overlap, revocation/expiry, different-row selection
during a held refresh, and privacy in logs, SQLite and browser storage. Two real
installation accounts were tested serially, each with two networks containing
the same channel/nickname; foreign tokens/sessions and a switched view were
rejected. The CMake executable also passed labelled WSS and real Chrome checks.

Affected regressions passed: nickname completion, NickServ, startup commands,
account/submission WSS, IRC roles/membership, channel part/topic, reconnect,
HTTP connections, templates, read WSS with the independent API worked example,
archive rejection, conversation/roster WSS including bounds, the live browser
suite and controlled IRC transport. Test commands are in the README and native
test projects. No schema change, service or dependency was added.

## Additive WSS contract

Preserve existing `/ws` envelopes, parameter sets, batches and resume positions. Once `conversation.open` succeeds, `members.open` opts in for its server, channel and generation. The first page returns state, membership, revision, case mapping and count. `members.page` uses an opaque cursor bound to that socket and snapshot. Limit pages to 128 members and 16 KiB of encoded JSON and keep one cursor per socket with a 15-second idle timeout refreshed only when advancing to the next page. Consume each cursor once so a reader cannot pin an old roster by repeating a page. Use decimal strings for counters. Reject malformed or stale requests and release cursors on completion or scope loss. A coalesced `members.changed` event carries scope and revision only. Assemble pages from one revision, discard them on membership or generation change, and fetch a replacement if a newer revision is pending. Retain write backpressure and recheck authorization before delivering pages. Document each new operation in the client reference when its stage ships. Treat `unknown_operation` as roster unavailable. [Existing WSS contract](conversation-api.md)

## Verification and release gate

- After plan approval, build and verify each stage from the exact sources to be committed before creating its implementation commit. Use the existing Windows x64 MSBuild solution and CMake/vcpkg paths. Register any new C++ files in the Visual Studio project and filters and check CMake source discovery. Build both ways for new source integration and final acceptance. Run Python fixtures sequentially with OpenSSL and free HTTPS port 44444. Use the existing native WSS/template checks and Playwright with Chrome and deployed `Web` files. [Testing commands](../README.md#testing)
- Preserve the 0.7 `WebRoutes` split, HTTP route contracts, TLS/origin and session rules in the upgrade, and existing history, unread, mention, send and recovery behavior. Run `Test/http_connections.py`, `Test/web_templates.py`, `Test/read_wss.py` and the independent `Test/api_worked_example.py` beside the stage checks. Verify same-named channels across server keys and accounts, switch during paging and recover a 0.7 subscription after disconnection. Compare existing HTTP contracts with the 0.7 baseline, accounting for the new roster markup and assets. [0.7 release acceptance](implementation-plan-0.7.md#release-acceptance)
- Seed disposable 0.7 `User.db` and `Archive.db` files with a saved account, two same-named channels on different servers, history, read state and a completed send. Open them with 0.8 and its `Web` files, follow the saved message link, send and recover a submission, then reopen with the matching 0.7 binary and assets. Verify schemas and existing records, and read an archived channel after restart with the roster unavailable. Preserve incompatible-file rejection using `Test/archive_startup.py`. The upgrade uses the existing config and requires no database migration.

## Release acceptance

Independent QA passed R1–R5 in 32 steps using Windows x64 Release builds from MSBuild and CMake, local IRC peers and Chrome. Both builds completed the initial roster on the first matching `366` after an unrelated rename in another channel. A rename involving a member of the selected channel still triggered a fresh query when needed. [Roster regression](../Test/roster_nick.py)

Both builds passed role precedence, keyboard completion with zero unintended sends, and private WHOIS with delayed replies. Isolation checks covered identically named channels on two IRC servers, concurrent tabs and sessions, and two accounts tested in separate installations.

The 0.7 → 0.8 → 0.7 round trip preserved saved message links, read positions, completed sends and reconnect recovery for the 0.7 client. Each build passed 129 HTTPS comparisons with nine expected Web changes and identical SQLite state.
