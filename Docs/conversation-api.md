# Conversation API

Use the signed-in account catalog to find a conversation, follow its history, acknowledge displayed messages and recover outgoing submissions. Conversation IDs are archive-wide decimal strings. The server resolves each ID under the signed-in account and its owning server.

## Supported operations

| Operation | Purpose |
| --- | --- |
| catalog.list | List saved servers and conversations with their IDs, kinds and targets. |
| account.open | Follow account catalog, connection state, unread and mention updates. |
| conversation.open | Open or resume one selected conversation. |
| conversation.read | Acknowledge its displayed read position. |
| submission.send / submission.action / submission.get | Send plain text or an action, or recover a durable submission. |
| irc.notice | Write a notice to an eligible explicit destination on the selected server. |
| irc.nick / irc.away | Change the selected server connection's nickname or away status. |
| peer.ensure | Find or create a private conversation by nickname or current member token on the selected server. |
| mentions.since | Read bounded mention recovery pages. |
| members.open / members.page | Read one consistent live roster, including member tokens and optional role prefixes. |
| members.whois | Explicitly request private structured identity for one current member token. |
| channel.topic / channel.role / channel.invite / channel.kick | Act on the selected channel and its current join or member scope. |

Use `unknown_operation` to identify a request outside the server's supported operations.


## Sign in and connect

Submit an HTTPS `POST /login` with an `application/x-www-form-urlencoded` body containing `user_id` and `password`. A successful response is HTTP 303 with a `__Host-SudaGureumSession` cookie. An independent client can use this cookie without loading a page. Never print the cookie or include it in URLs.

Open `wss://<host>:44444/ws` with that cookie. The upgrade requires TLS, GET, HTTP/1.1 and WebSocket version 13. Supply an `Origin` that exactly equals `https://` followed by the request's `Host` header, including its port when present. A browser supplies this automatically when connecting from the same origin. Independent clients must supply it explicitly. Missing or different origins receive HTTP 403. Missing, invalid or revoked sessions receive HTTP 401. Other upgrade paths and query strings receive HTTP 404. Invalid upgrade metadata receives HTTP 400. The server negotiates no extensions or subprotocol.

Sessions have a fixed lifetime of 24 hours after sign-in by default. Activity does not renew them. `web_session_lifetime_sec` changes the lifetime for newly created sessions. Logout, replacement by a successful sign-in using that cookie, expiry and process shutdown close associated sockets. Server-side expiry uses a steady clock and a one-second cleanup timer. Every request and private delivery also checks the deadline, so delayed timer processing cannot extend access. Revocation discards pending application output and aborts the transport promptly. A client may observe EOF without a WebSocket close frame. Sign in again before reconnecting. IRC collection continues independently.

Use a trusted HTTPS certificate. If a reverse proxy is used, preserve the browser's Host and Origin and forward the upgrade to the TLS listener.

## Envelopes and scalar values

Send UTF-8 JSON objects in text messages. Field names and operation names are case-sensitive. Each request has these envelope fields and an optional operation-specific `params` object:

```json
{"type":"request","id":"catalog-1","op":"catalog.list"}
```

`id` and `op` are nonempty strings of at most 64 UTF-8 bytes. Choose a distinct correlation ID for every outstanding request on a connection. A result or error echoes that ID once. Concurrent requests can be outstanding, and clients must correlate by ID instead of assuming response order.

A successful result contains operation data:

```json
{"type":"result","id":"catalog-1","data":{"servers":[]}}
```

Errors have a stable code:

```json
{"type":"error","id":"catalog-2","error":{"code":"unknown_operation"}}
```

| Code | Meaning | Client action |
| --- | --- | --- |
| `invalid_request` | Invalid JSON or request envelope, including extra or duplicate fields. | Correct the request. The ID is null when no unambiguous valid ID can be read. |
| `unknown_operation` | The operation is unavailable. | Use an operation in this reference. |
| `unavailable` | The operation could not complete. | Retry reads while the session is valid; recover a send by lookup. |
| `conversation_not_found` | The server/conversation pair is outside this account's saved catalog. | Refresh discovery and preserve the owning server key. |
| `invalid_content` | Send text violates the IRC line constraints. | Keep and correct the text before a new attempt. |
| `submission_conflict` | This attempt ID already belongs to different text. | Keep its saved identity/text and look up the original outcome. |
| `submission_not_found` | No durable attempt exists for this ID in this conversation. | Retain its text; require an explicit new-attempt decision. |
| `invalid_read_position` | The displayed message is not in this conversation. | Acknowledge an actual displayed conversation message. |
| `stale_scope` | The roster request no longer belongs to the selected conversation or IRC membership. | Open the current conversation and roster again. |
| `stale_cursor` | The roster cursor expired, was consumed, or its snapshot became unavailable. | Discard partial pages and open the roster again. |

Unsolicited application events use a distinct form with no request ID:

```json
{"type":"event","event":"event.name","data":{}}
```

Discovery emits no unsolicited events. Conversation subscriptions emit `conversation.batch`, account subscriptions emit `account.batch`, and opted-in rosters emit `members.changed`. Clients should route events separately from correlated replies.

## Live members

After `conversation.open` selects a channel, use its `conversation` ID as the `channel`
field for `members.open`, together with the same `server` and `generation` on that socket:

```json
{"type":"request","id":"members-1","op":"members.open","params":{"server":"network","channel":"1","generation":"view-1"}}
```

The first page and every subsequent page have the same shape:

```json
{"type":"result","id":"members-1","data":{"server":"network","channel":"1","generation":"view-1","state":"ready","membership":"2","revision":"17","case_mapping":"rfc1459","mapping_generation":"0","availability_generation":"3","count":"130","members":[{"nickname":"Collector","member":"opaque-member-token","prefix":"@"}],"cursor":"opaque-next-page"}}
```

`state` is `loading`, `ready` or `unavailable`. Only `ready` has a decimal count
and member entries. Other states have a null count, an empty array and a null
cursor. The local user is included once. `membership`, `revision`,
`mapping_generation` and `availability_generation` are opaque decimal counters; compare them as integers or
decimal strings without losing precision. `case_mapping` is `ascii`, `rfc1459`,
`rfc1459-strict`, `strict-rfc1459` or `unknown`. Unknown mappings use exact
nickname spelling. Display nicknames as text.

Members in `members.open` and `members.page` may include a `prefix` string with
the highest known role symbol; the field is absent when no role is known.
Keep `nickname` separate. Role changes advance the revision and emit
`members.changed` without changing the count. Symbols and precedence follow
the server's `PREFIX` advertisement, with conventional defaults when absent.

If `cursor` is non-null, request `members.page` with exactly the same three scope
fields and `cursor`. Each successful page consumes its cursor once and replaces
it with the next token or null. Pages contain at most 128 members, and the entire
encoded result is at most 16 KiB. A socket retains at most one immutable snapshot
cursor, expiring after 15 seconds without successful advancement. Repeating a
page, switching conversation, changing IRC membership or changing the case
mapping invalidates the cursor. Mapping generations prevent reuse even if the
mapping changes back. Availability generations also retire snapshots when loading
or unavailable replaces a ready roster in the same membership. A new
`members.open` replaces the old cursor. An invalid queued response can only
release the cursor that response originally issued.

```json
{"type":"event","event":"members.changed","data":{"server":"network","channel":"1","generation":"view-1","membership":"2","mapping_generation":"0","availability_generation":"3","revision":"18"}}
```

This coalesced event contains scope and revision only. Fetch a replacement
snapshot; it does not carry a delta. Assemble pages from one revision. If a newer
revision arrives during paging, publish the complete snapshot and fetch again.
Keep the last complete same-membership snapshot visible while paging. If
membership, mapping generation, availability generation, conversation generation or socket changes,
discard both displayed and partial data immediately. Invalidate member actions
while the displayed snapshot is stale. Queued pages are revalidated immediately
before writing and become a correlated error if their scope or data is retired.
All three subscription types share bounded, fair write scheduling.

The roster exists only in account memory and is never stored in the archive.
Initial NAMES assembly allows 15 seconds, 50,000 members and 8 MiB including
buffered membership changes. Overflow or timeout discards partial data and leaves
history and sending available. During initial assembly, a bounded index defers
potential NICK changes until either folded endpoint occurs in that channel's
NAMES or an explicit channel membership/role event. A related rename drains the
old assembly and requests fresh NAMES, avoiding assumptions about nickname reuse
across chunks. An unrelated connection-wide NICK leaves loading and the matching
terminator unchanged and sends no extra query. Connection-wide QUIT alone does
not establish membership. Ambiguous CASEMAPPING identities also cause resynchronization.
If previously distinct saved channels become equivalent,
both rosters are unavailable until their ownership is unambiguous. An unfinished
unlabeled NAMES stream retired by departure makes same-channel rejoins unavailable
for the rest of that IRC connection; no old terminator lifts that guard. Reconnect
starts fresh. Ambiguous channel replies cannot terminate an initial stream;
overlapping streams retired by a channel collision likewise wait for reconnect.
Treat `unknown_operation` from an older server as roster unavailable.

### Built-in browser integration hooks

The history view exposes `#channel-members` with `data-state`, `data-membership`
and `data-revision`, plus `#members-count`, `#members-status` and `#members-list`.
Each `.member-row[data-nickname]` contains a separate `.member-prefix`,
`.member-nickname` and `.member-actions` span. The actions span contains the explicit WHOIS button; the row carries its opaque
member token in data-member.

`window.SudaRoster.snapshot` is null or a complete immutable page-shaped object
with all members and a null cursor. `window.SudaRoster.current` is true only for a
current ready snapshot. `sudagureum:roster` carries each complete replacement or
null on scope loss. `sudagureum:roster-stale` suspends new actions when
a newer revision is announced, without discarding a complete same-membership
list. Completion requires `current`. WHOIS retains an existing same-token selection
during provisional refresh and applies a pending reply only after confirmation;
clicking a different visible row retires that selection even while refreshing.
Every member action revalidates server scope at dispatch. No roster data is placed in browser storage. Rendering builds
at most 128 rows per batch off-DOM, then replaces the visible list atomically.

Archive IDs and revision counters are decimal strings, including values greater than JavaScript's safe integer range. Keep them as strings for identity and transport. No revisions are returned by discovery. Server keys and process epochs are opaque strings. Never derive server identity from display names, hostnames or channel names.

## List servers and conversations

`catalog.list` returns the signed-in account's saved catalog:

```json
{
  "type":"result",
  "id":"catalog-1",
  "data":{
    "servers":[
      {"key":"network-a","name":"Work","conversations":[{"id":"9007199254741011","kind":"channel","target":"#dev"},{"id":"9007199254741013","kind":"peer","target":"Alice"}]},
      {"key":"network-b","name":"Community","conversations":[{"id":"9007199254741012","kind":"channel","target":"#dev"}]}
    ]
  }
}
```

Each server has a stable `key`, display `name` and saved `conversations`. Each row supplies its stable `id`, `kind` and display `target`. A channel's `target` is the IRC channel name. A peer's `target` is the addressed nickname. Use the ID in requests. A channel remains discoverable after leaving it or stopping its server. Request discovery again for a fresh snapshot.

Two channels named `#dev` on different servers remain distinct. Preserve each owning server key with its conversation ID. Credentials, channel keys, startup commands, account identifiers and editor settings are excluded. The catalog does not grant authority for later writes.

A signed-in HTTPS client opens `/history?conversation=<id>`. Use `&before=<message-id>` for an earlier page or `&message=<message-id>#message-<message-id>` for an exact passage. Use one boundary at a time. An exact message must belong to the selected conversation. Visiting the URL alone does not acknowledge reading.

Shared WSS history, read and submission operations use `{server,conversation}`. The roster, WHOIS and `channel.*` operations use `channel` for the same ID after selecting a channel. Their join, membership and member tokens retain their existing meanings.

## Follow the account catalog and connection state

Install one account subscription per socket, independently of its selected conversation:

```json
{"type":"request","id":"account-1","op":"account.open","params":{"generation":"account-view-1"}}
```

`generation` is a nonempty string of at most 256 UTF-8 bytes. An optional `mentions_before` positive decimal message ID selects an older mention page. Extra or duplicate parameters receive `invalid_request` and preserve the previous subscription. A successful open replaces only the account subscription and returns current state, including after reconnect when the conversation has no missed entries. An `unavailable` result detaches the account subscription; reopen to retry.

The result and `account.batch` event data share this shape:

```json
{
  "generation": "account-view-1",
  "scope": "opaque-public-account-scope",
  "notification_scope": "opaque-public-notification-scope",
  "epoch": "opaque-process-epoch",
  "revision": "1",
  "state": {
    "mention_through": "9007199254741021",
    "servers": [
      {
        "key": "network-a",
        "name": "Work",
        "label": "Work",
        "edit_revision": "opaque-edit-token",
        "desired_connection": true,
        "connection": {
          "state": "connected",
          "diagnostic": "",
          "retry_eligible": false,
          "retry_token": "",
          "channel_types": "#&"
        },
        "conversations": [
          {
            "id": "9007199254741011", "kind": "channel", "target": "#dev",
            "desired_membership": true,
            "membership": {
              "state": "joined",
              "reason": ""
            }
          },
          {
            "id": "9007199254741013", "kind": "peer", "target": "Alice"
          }
        ]
      }
    ],
    "unread": {
      "revision": "13",
      "conversations": [
        {
          "conversation": "9007199254741011", "read_position": "9007199254741019", "count": "1"
        },
        {
          "conversation": "9007199254741013", "read_position": "0", "count": "1"
        }
      ]
    },
    "mentions": {
      "revision": "13",
      "before": null,
      "more": false,
      "entries": [
        {
          "message": "9007199254741020",
          "server": "network-a",
          "sender": "Alice",
          "text": "Hello, Collector",
          "target": "/history?conversation=9007199254741011&message=9007199254741020#message-9007199254741020",
          "conversation": "9007199254741011"
        }
      ]
    }
  }
}
```

Replace the complete `state` after applying a batch, subject to the unread revision rule below. Match each `unread.conversations[].conversation` to `servers[].conversations[].id`. Preserve server keys and conversation IDs. `name` is the saved display name; `label` disambiguates duplicate names as on the Servers page. Channel membership uses the conversation state names. Connection state is `stopped`, `connecting`, `connected`, `waiting_to_retry` or `needs_attention`; `diagnostic` is public plain text. Retry eligibility and its opaque `retry_token` can populate the existing authenticated HTTPS `/server/retry` form, which still requires CSRF protection. They are not authorization. Automatic retry timing is not exposed by the existing Servers view.

`edit_revision` changes when saved connection settings are accepted, even if connection status stays unchanged. It only invalidates a cached editor snapshot: fetch saved values through the signed-in HTTPS settings flow and preserve its concurrent-edit checks and unsaved form values. The token can change after a process restart. Passwords, channel keys, startup commands, saved endpoint/nickname editor values and credential revisions are excluded from the account stream. Duplicate-name labels may include the endpoint used for disambiguation, as on the existing Servers page.

`connection.channel_types` gives the connected IRC attempt's effective channel prefixes for the server. A null or missing field means the client has no current value. The service uses `#&+!` until the server supplies a valid `CHANTYPES` value. Prefixes must be printable ASCII characters allowed in a channel name. An invalid advertisement leaves that server's previous effective value in use. Explicit `CHANTYPES=` sets an empty string and accepts no channel prefixes. Changes to the effective value refresh the account snapshot. The membership service validates each submitted name against the current attempt.

Discard a mismatched generation. Within one subscription and epoch, ignore revisions no greater than the last applied revision. Revisions order complete deliveries, not individual profile edits, and restart at `1` on each successful open. Use a new generation for every open/reconnect. Account state is resnapshotted on changes, so coalescing may omit intermediate states while retaining current state. Registration, worker failures, retries, stops, joins, profile additions and edits wake the subscription without chat traffic. Unchanged state produces no periodic events. Account and conversation delivery share one bounded transport and take turns during conversation recovery. Closing or revoking the socket detaches both subscriptions.

### Unread counts and the displayed mention page

Every account batch includes all saved conversation counts and read positions, including zero counts, and up to 50 current unread mentions in decreasing message ID order. `unread.revision` and `mentions.revision` are equal: both queries run under one archive lock and read transaction. Counts include incoming archived chat messages, excluding notices and outgoing messages/echoes. Mentions retain the nickname match recorded when IRC received the message; a later nickname change does not rematch history. Each mention carries stable message/server/conversation identity, plain sender/text and its exact same-origin HTTPS `target`. Opening the link reads the archived context even when the entry predates recent history, and does not acknowledge reading.

With no `mentions_before`, the page contains the latest mentions. When `more` is true, use the last entry's `message` as `mentions_before` in another `account.open` with a new generation. That subscription follows the fixed exclusive message boundary: later messages can update counts without displacing the older page, while acknowledgements remove read rows and fill from remaining older rows. `before` echoes the chosen boundary or is null. An empty older page can still have unread mentions on the latest page. Omit `mentions_before` to return to the latest page. Page boundaries are selection parameters, not recovery positions: reconnect always returns current unread state for the selected page.

The existing HTTPS `/read` path wakes account subscriptions after successful progress, including reads made from another tab or session. Already-read acknowledgements succeed without moving the position or emitting an unchanged batch. Unread revision advances after committed incoming messages, new saved conversations and actual read progress; reads of snapshots do not advance it. Revisions are process-local and meaningful within `epoch`, independent of the outer per-subscription delivery revision. On an epoch change, replace cached unread state from the fresh account snapshot.

Signed-in HTTPS `GET /unread` returns `conversations` rows with `server`, `conversation`, `kind`, `target`, `read_position` and `unread`. WSS calls that count `count`. HTTPS can also return `row_html` for newly listed rows and `server_names` for navigation. `/unread-channels` and `/unread-channels/updates` list channels only.

Within the current epoch, compare `unread.revision` with the most recent account snapshot or read result's `unread_revision`. Apply counts and mentions together only if the incoming revision is at least that value. An earlier account frame must not restore mentions cleared by a newer read result. Apply a successful read result immediately to its conversation's position/count and remove mentions in that conversation through that position, then let the next full account snapshot fill the page. Associate an outstanding read with the epoch in which it was dispatched and ignore its response after that epoch has changed. `Account.apply` and `Account.acknowledge` in the independent client demonstrate this ordering.

`scope` is the existing public cross-tab coordination scope shared by tabs using the same sign-in cookie. Independently signed-in sessions can have different scopes while receiving the same account state. It contains no account name and grants no authentication, subscription or mutation authority. Do not send it as a read/write credential. Complete account snapshots remain private to the authenticated socket.

### Recover new mentions for open-browser notifications

Every account batch also includes `notification_scope`, an opaque public identity derived from the authenticated account and stable across its sign-ins on this origin. It coordinates browser-local preferences and claims and grants no authority. `state.mention_through` is the account's current archive message boundary, including when `mentions_before` selects an older page or no unread mentions remain. It is a decimal string and changes wake the existing account subscription; clients need no update polling.

`mentions.since` reads an ascending page independently of the displayed mention page:

```json
{"type":"request","id":"notification-page","op":"mentions.since","params":{"after":"9007199254741019"}}
```

The result contains `through`, `more` and `entries`. Each entry has the same `message`, `server`, `conversation`, `sender`, `text` and `target` fields as account mentions. At most 50 incoming receipt-time mentions are returned, strictly after `after`. Account ownership, saved-channel eligibility and outgoing-echo exclusions are identical to the mention list. Saved read positions do not filter this receipt feed: a visible unfocused window or independent client can acknowledge a new mention before an open notification client recovers it. Only a focused visible conversation suppresses the bundled browser's notification. Apply the page before saving `through`, then request the next page from it while `more` is true. A final `through` can advance past non-mention archive entries. Decimal boundaries must be nonnegative signed-64-bit strings; extra or malformed parameters receive `invalid_request`.

Send `params:{}` to obtain only the current `through` with an empty `entries` array and `more:false`. Use this baseline on explicit opt-in, so permission approval does not announce earlier mentions. A still-open browser group retains its applied boundary through socket reconnect and tab handover and drains every page on recovery. When every tab has closed, a new group establishes a fresh baseline from its initial account snapshot; mentions collected during the absence remain in the signed-in list without historic notifications. No service worker, Web Push subscription or database migration is involved.

The bundled browser coordinates exact server/conversation focus with lifetime Web Locks and commits a browser-local IndexedDB claim before each native notification call. This gives at most one invocation per archive message across participating tabs and reconnects, including messages suppressed because a focused visible tab already displays that conversation. A crash after the claim can lose a notification, while the archived mention remains available. Enabling requires an explicit permission gesture. Disabled, unavailable, denied or revoked permission falls back to the mention view. Logout/expiry ends native delivery with the authenticated connection. Clicking a notification navigates to its exact HTTPS message target.

## Open and follow a conversation

Use one selected conversation per socket. Supply the exact owning server key and decimal `conversation` ID from discovery, and a client-chosen nonempty `generation` string (up to 256 bytes):

```json
{"type":"request","id":"open-1","op":"conversation.open","params":{"server":"network-a","conversation":"9007199254741011","generation":"view-1"}}
```

The result's `data`, and subsequent `conversation.batch` event `data`, share this form:

```json
{
  "server": "network-a",
  "conversation": "9007199254741011",
  "generation": "view-1",
  "mode": "snapshot",
  "history": "recent",
  "reset": null,
  "more": false,
  "entries": [
    {
      "id": "9007199254741020",
      "timestamp": "1796000000000",
      "sender": "Alice",
      "kind": "message",
      "direction": "incoming",
      "text": "Hello"
    }
  ],
  "position": {
    "server": "network-a",
    "conversation": "9007199254741011",
    "epoch": "opaque-process-epoch",
    "message": "9007199254741020",
    "submission": "12",
    "gap": "0",
    "send": "2"
  },
  "state": {
    "topic": {
      "text": null,
      "state": "waiting",
      "revision": "0"
    },
    "membership": {
      "state": "joined",
      "reason": "",
      "membership_revision": "opaque-saved-membership-token"
    },
    "send": {
      "available": true,
      "feedback": ""
    },
    "collection": {
      "state": "collecting",
      "more": false,
      "gaps": []
    },
    "submissions": {
      "more": false,
      "changes": []
    },
    "controls": {
      "available": true,
      "join": "opaque-token"
    }
  },
  "kind": "channel"
}
```

Without a continuation position, the initial result contains at most 50 recent archived messages in increasing archive ID order. Subsequent events contain at most 50 later entries, including arrivals committed while the snapshot was read. Entries use stable archive IDs, receipt timestamps as decimal Unix milliseconds, a kind, and `incoming` or `outgoing` direction. Text and sender are plain UTF-8 strings, never HTML. IRC action/control text remains in `text` for the client to present. Outgoing entries associated with a submission also expose `submission`, `outcome` and `error`. An empty conversation has message position `"0"`.

Apply a complete batch before advancing its position. A successful open replaces the previous subscription; discard any event whose generation differs from the selected view. Invalid requests and unknown conversations preserve the current subscription. If a valid open fails with `unavailable`, reopen the selected conversation: the server detaches its subscription. Saved history is available for stopped or archived memberships. Opening a conversation does not mark it read.

`catalog.list` accepts no params. `conversation.open` requires the three string fields above and accepts an optional `position` object described below; duplicate or unknown fields are invalid. Server keys are limited only by the transport request bound. The server registers interest before reading, drains committed entries after the snapshot boundary, and serializes results and events on the connection. A notification only schedules work outside IRC and archive locks. Notifications coalesce while delivery waits.

For a channel, the following excerpt shows its state and the four progress counters in its position:

```json
{"state":{"topic":{"text":"Work","state":"current","revision":"1"},"membership":{"state":"joined","reason":"","membership_revision":"opaque-saved-membership-token"},"send":{"available":true,"feedback":""},"collection":{"state":"collecting","more":false,"gaps":[]},"submissions":{"more":false,"changes":[]},"controls":{"available":true,"join":"opaque-token"}},"position":{"message":"9007199254741020","submission":"12","gap":"0","send":"2"}}
```

Replace the returned state on every batch. A channel supplies topic, controls, membership, send availability/feedback, collection and submissions. Topic state is `waiting` (text null), `current`, or `last_known`; an empty current text means no topic. Membership is `joining`, `joined`, `refused`, `leaving`, `archived`, or `stopped`. Collection is `waiting`, `collecting`, `interrupted`, `unknown`, or `absent`. A web transport outage alone creates no IRC collection gap.

The channel state includes an opaque saved `membership_revision`. It changes when the membership is deselected, selected again, or retried with a saved key decision, and after a service restart. IRC connection, JOIN progress and roster changes preserve it. The history page supplies the same revision with the leave form. Submit the most recently observed eligible channel state to `POST /part` with the form's `channel` and `csrf`, plus `mode=composer` and `membership_revision`. HTTP 204 confirms that the departure was saved. The live membership state reports IRC departure progress. HTTP 409 means the observed membership can no longer be left. The native form continues to submit `channel` and `csrf` and redirects to history on success.

Upsert `collection.gaps` by `id`. A gap has decimal string `id` and `after_message`, Unix millisecond `stopped_at`, nullable `resumed_at`, boolean `uncertain_start`, `reason` (`outage` or `planned_absence`) and nullable `left_at`. Subsequent batches repeat the most recent gap so its resume time can be updated in place. A batch contains at most 100 gaps; `more` continues in following batches.

Upsert `submissions.changes` by submission `id`. Each record includes `text`, `state` (`pending`, `awaiting_feedback`, `sent`, `failed`, `unknown`), `sender`, nullable archived `message` ID and `error`. Repeated records can reflect changes to an already rendered outgoing entry. Changes may overlap; the latest delivered record wins. At most 50 submission changes appear per batch. Outcomes from the HTTPS send form are included even when no chat message was archived.

Positions include the durable submission change revision (`submission`), last collection gap (`gap`), and process-local send change revision (`send`). These are progress markers, not counts. Initial opens include up to 50 recent unsettled/error submissions and the latest 100 collection gaps, with current high-water marks; they do not replay years of past successful sends or gaps. Displayed outgoing entries retain their own outcome context. Older history remains available through HTTPS. Topic, membership, availability, feedback, collection and outcome changes wake the subscription without requiring chat text. Identical idle state does not produce a periodic stream.

### History views

The default view contains only archived chat rows (type 5), including ACTION. Its position and entry format are unchanged. Add the optional top-level parameter `"history_view":"messages_and_notices"` to `conversation.open` to include archived notices (type 4) in the same ascending archive-ID order. The built-in browser uses this view for recent, earlier and exact HTTPS history and for WSS. Legacy HTTPS `/updates` remains chat-only.

A mixed position has the additional string field `"history_view":"messages_and_notices"`. In this view, `position.message` names the last applied chat or notice ID in the selected conversation. A notice-only page advances this cursor. A view mismatch returns `fresh_state`, `history:"recent"` and `reset:"history_view_mismatch"`. Save the entire position and include the same top-level view when resuming, including after a service restart. IDs are stable across views. Use them to avoid displaying a row twice.

A mixed entry with `kind:"notice"` includes the sender, direction, timestamp and plain body. It has no durable submission fields. Render the body literally. Notices never advance read position, change unread counts for an existing conversation, create mentions or serve as collection gap boundaries. Use the newest eligible visible chat ID for `conversation.read`. A notice ID receives `invalid_read_position`.

## Resume after a disconnect

Save the complete `position` only after applying the entire batch. Include it unchanged in the next open, with a new view generation:

```json
{"type":"request","id":"resume-1","op":"conversation.open","params":{"server":"network-a","conversation":"9007199254741011","generation":"view-2","position":{"server":"network-a","conversation":"9007199254741011","epoch":"opaque-process-epoch","message":"9007199254741020","submission":"12","gap":"0","send":"2"}}}
```

The default position object requires exactly `server`, `conversation`, `epoch`, `message`, `submission`, `gap` and `send`, all strings. Counters must be nonnegative decimal values fitting a signed 64-bit integer, except `send`, which fits an unsigned 64-bit integer. Malformed objects receive `invalid_request`. Positions are conversation-specific and are never authority for access.

The first result describes how the position was handled:

| `mode` | `history` | Meaning |
| --- | --- | --- |
| `snapshot` | `recent` | No position was supplied. Replace the displayed recent window. |
| `resumed` | `continued` | The saved message and durable progress were usable. Upsert entries after the saved message ID. |
| `fresh_state` | `continued` | The message boundary is valid, but some other state needs reconciliation. Keep messages and apply the missed entries and current transient state. |
| `fresh_state` | `recent` | The position belongs to another conversation or view, or its archive boundary is unavailable. Replace the view with recent history. |

`reset` is null on an ordinary open/resume. A fresh-state result explains the reason: `conversation_mismatch`, `history_view_mismatch`, `message_boundary_unavailable`, `durable_position_unavailable`, `process_restarted`, or `transient_position_unavailable`. To explicitly reopen current recent history, omit `position`. A fresh-state result already installs the replacement subscription. Current topic, membership, send availability/feedback and collection state are reconciled on every reconnect, even when no messages were missed.

The random process `epoch` changes on restart. `send` and topic revisions are meaningful only within that epoch. A restart resets transient continuity while preserving valid archive message, submission and gap boundaries. Missed messages continue from the saved ID even when transient state resets; saved unfinished submission outcomes are reconciled with their current records. If either durable submission/gap position is invalid, `durable_position_unavailable` takes precedence over an epoch change: clear both cached submissions and gaps and apply the returned bounded current snapshots, while retaining validated messages and continuing from their boundary. All transient state is replaced from the batch as usual.

`more` is true while additional catch-up batches are pending. Apply the initial result and successive `conversation.batch` events until a batch has `more:false`; an empty catch-up returns `more:false` immediately. Events use `mode:"live"`, `history:"continued"` and a null reset. Live changes can continue after catch-up completes. Catch-up reads one bounded batch only when the preceding write completes. A slow socket therefore does not accumulate the entire missed history in memory or block a healthy connection.

Upsert messages by archive ID, submissions by submission ID, and gaps by gap ID. Delivery may overlap when the last received batch was applied but its position was not saved. Apply records before saving the position, so a crash produces harmless replay. A position in the middle of a multi-batch catch-up is resumable. Do not move a saved position forward merely because a request was sent or a frame started arriving.

## Send and recover one submission

The request correlation `id` identifies exactly one WSS reply. The separate submission `params.id` is a client-created, 32-character lowercase hexadecimal identity for one attempted IRC send in one conversation. Persist that identity and its exact text before sending. These operations do not require an active conversation subscription and always resolve `server` and `conversation` under the authenticated account.

```json
{"type":"request","id":"send-request-1","op":"submission.send","params":{"server":"network-a","conversation":"9007199254741011","id":"0123456789abcdef0123456789abcdef","text":"Hello from the API"}}
{"type":"result","id":"send-request-1","data":{"server":"network-a","conversation":"9007199254741011","id":"0123456789abcdef0123456789abcdef","text":"Hello from the API","state":"pending","feedback_pending":false,"detail":"","archive_id":null}}
{"type":"request","id":"lookup-request-1","op":"submission.get","params":{"server":"network-a","conversation":"9007199254741011","id":"0123456789abcdef0123456789abcdef"}}
```

Both operations return the same data shape. `state` is `pending`, `sent`, `failed` or `unknown`. A `sent` record with `feedback_pending:true` is still awaiting IRC feedback; preserve its text until feedback settles. `archive_id` is a nullable decimal archive ID and `detail` is plain text. Conversation batches publish later outcomes as documented above; their `awaiting_feedback` state corresponds to `sent` with `feedback_pending:true` here. Route replies using their explicit server/conversation, even if the selected conversation changed while the request was pending.

`submission.send` requires exactly four string parameters and `submission.get` exactly three. Sending requires one nonempty UTF-8 line, with no NUL, CR, LF or CTCP delimiter, fitting the IRC 512-byte frame limit including the IRC target and protocol overhead. Malformed fields return `invalid_request`; unacceptable text returns `invalid_content`. Unknown or mismatched conversations return `conversation_not_found`. Reusing a saved identity with different text returns `submission_conflict` without sending. Repeating it with identical text returns its saved reservation/outcome without transmitting again. `submission.get` returns `submission_not_found` when there is no record. Storage failures return `unavailable`; they do not prove whether an attempt reached IRC.

After a lost send reply, reconnect and call `submission.get` using the persisted identity. Never automatically issue another `submission.send` during recovery. Retain text when the lookup is absent, unavailable or `unknown`; let the user decide whether to make a new attempt with a new identity. A result is a local archived outcome, not proof that every IRC peer received it. The independent client's `send_submission` and `get_submission` correlate one request each and never retry a mutation. Its CLI accepts `--send "text" --submission-id <saved-identity>` or `--lookup --submission-id <saved-identity>` together with `--server` and `--conversation`.

## Acknowledge displayed reading

Send this command only when the client is visible and following the conversation's live end, after it applies a complete batch and displays the message. A background client or one reading an older passage should keep receiving without acknowledging. The browser requires the latest rendered chat row to be in the visible viewport. The server cannot determine a remote client's visibility; it enforces account, server, conversation and real-message ownership for every write.

```json
{"type":"request","id":"read-request-1","op":"conversation.read","params":{"server":"network-a","conversation":"9007199254741011","displayed":"9007199254741020"}}
{"type":"result","id":"read-request-1","data":{"server":"network-a","conversation":"9007199254741011","epoch":"opaque-process-epoch","read_position":"9007199254741020","unread":"0","unread_revision":"19"}}
```

The three parameters are required strings, with no additional fields. `displayed` must be a positive decimal ID of an archived chat message in this authenticated conversation. Malformed IDs return `invalid_request`; a real-looking boundary outside this conversation returns `invalid_read_position`. An unknown or mismatched server/conversation returns `conversation_not_found`. Public account/cross-tab scope tokens never authorize this write and are not accepted as parameters. No conversation subscription is required.

`read_position` is the saved maximum, so repeating an acknowledgement or delivering an older one later cannot move it backward. `unread` counts incoming chat messages remaining after that saved boundary, including arrivals after the displayed message. The result and subsequent account snapshots refer to the same process `epoch` and atomic `unread_revision`. Apply them monotonically using the account ordering above; a delayed result cannot erase a newer count/mention update. Keep the epoch observed when dispatching the command, require the result epoch to match, and ignore it after a process change. A read affects only its conversation. Successful advancement wakes account subscriptions, including those in other sessions; identical repeated acknowledgements do not advance the revision. `Client.acknowledge_read` and `Account.acknowledge` demonstrate the wire operation and immediate local application.

## Receive and read a private conversation

While the service is connected to IRC, an incoming user PRIVMSG or supported ACTION to its current nickname creates or reuses a peer on that server and archives the message, even with every browser closed. The catalog entry and unread count become visible after commit. An own echo to a peer is outgoing. Private notices, other CTCP requests, NickServ authentication and attributed startup traffic do not open conversations. Channel mentions and their notification feed exclude peer messages.

In the mixed account example above, `Alice` has a peer row and one unread message. Its account row has only `id`, `kind` and `target`. Join and membership belong to the channel row. The account snapshot carries the peer's count, and opening its history returns the body. The saved HTTPS link in this example is `/history?conversation=9007199254741013`. Saved history is readable after restart or while IRC is disconnected.

```json
{
  "type": "request",
  "id": "peer-open-1",
  "op": "conversation.open",
  "params": {
    "server": "network-a",
    "conversation": "9007199254741013",
    "generation": "peer-view-1"
  }
}
```

For example, a stopped server can return this recent history:

```json
{
  "type": "result",
  "id": "peer-open-1",
  "data": {
    "server": "network-a",
    "conversation": "9007199254741013",
    "kind": "peer",
    "generation": "peer-view-1",
    "mode": "snapshot",
    "history": "recent",
    "reset": null,
    "more": false,
    "entries": [
      {
        "id": "9007199254741021",
        "timestamp": "1796000001000",
        "sender": "Alice",
        "kind": "message",
        "direction": "incoming",
        "text": "Are you there?"
      }
    ],
    "position": {
      "server": "network-a",
      "conversation": "9007199254741013",
      "epoch": "opaque-process-epoch",
      "message": "9007199254741021",
      "submission": "0",
      "gap": "0",
      "send": "0"
    },
    "state": {
      "send": {
        "available": false,
        "feedback": ""
      },
      "submissions": {
        "more": false,
        "changes": []
      }
    }
  }
}
```

The batch's `kind` identifies the conversation. Each entry's `kind` describes a message or notice. Peer state contains send availability/feedback and submission changes. Its gap position remains `"0"`. Apply the full batch before saving its position for reconnect. After displaying the live end in a visible view, acknowledge the actual displayed message:

```json
{
  "type": "request",
  "id": "peer-read-1",
  "op": "conversation.read",
  "params": {
    "server": "network-a",
    "conversation": "9007199254741013",
    "displayed": "9007199254741021"
  }
}
```

```json
{
  "type": "result",
  "id": "peer-read-1",
  "data": {
    "server": "network-a",
    "conversation": "9007199254741013",
    "epoch": "opaque-process-epoch",
    "read_position": "9007199254741021",
    "unread": "0",
    "unread_revision": "14"
  }
}
```

A peer read advances that peer only. `account.batch` supplies the resulting counts to other signed-in views. Peer identity uses the account, stable server key and nickname under the IRC worker's case mapping. Exact spelling is used for an unsupported mapping. A nickname change can lead to a separate history. Opening a saved ID offline requires no new nickname resolution.

## Reply to a saved peer

When `state.send.available` is true, the same submission operations send to the selected peer. The server must be ready and the saved nickname mapping must match the active worker. Self and NickServ are ineligible destinations. A shared channel or channel join is unnecessary. For Alice's saved conversation, these are two separate intentional sends:

```json
{"type":"request","id":"peer-send-1","op":"submission.send","params":{"server":"network-a","conversation":"9007199254741013","id":"aa000000000000000000000000000001","text":"Yes, I'm here."}}
```

```json
{"type":"request","id":"peer-action-1","op":"submission.action","params":{"server":"network-a","conversation":"9007199254741013","id":"aa000000000000000000000000000002","text":"waves hello"}}
```

Supply plain action text. The durable result for the second request represents the canonical payload as `"\u0001ACTION waves hello\u0001"` in JSON. Both operations use the outcome fields described under Send and recover one submission. A matched own echo settles its reservation once. An attributable IRC 401 can fail the send. An away reply (301) is advisory feedback.

Persist the account, server, kind, conversation ID, submission ID and original input before sending. If the action reply is lost, reconnect and look up that same attempt:

```json
{"type":"request","id":"peer-action-lookup","op":"submission.get","params":{"server":"network-a","conversation":"9007199254741013","id":"aa000000000000000000000000000002"}}
```

```json
{
  "type": "result",
  "id": "peer-action-lookup",
  "data": {
    "server": "network-a",
    "conversation": "9007199254741013",
    "id": "aa000000000000000000000000000002",
    "text": "\u0001ACTION waves hello\u0001",
    "state": "sent",
    "feedback_pending": false,
    "detail": "",
    "archive_id": "9007199254741023"
  }
}
```

An absent, failed or unknown attempt keeps the text available for explicit editing. For an action, restore the original `/me` input. For a plain payload starting with a slash, escape it as literal composer text. Lookup never retransmits the message.

## Send a notice

After a successful `conversation.open`, request `irc.notice` on the same signed-in WSS connection. Supply exactly `server`, `conversation`, `generation`, `target` and `text` as strings. The first three identify the originating selection. The destination is a single eligible nickname or unambiguously joined channel on that server. A nickname can receive a notice without sharing a channel. The notice body is one nonempty UTF-8 line. NUL, CR, LF, CTCP delimiters, credential material and target lists, masks and status prefixes are rejected. The IRC command portion can use up to 512 bytes including CRLF. Negotiated IRCv3 message tags use their separate framing allowance.

```json
{"type":"request","id":"notice-1","op":"irc.notice","params":{"server":"network-a","conversation":"11","generation":"view-1","target":"Alice","text":"Change of plans"}}
{"type":"result","id":"notice-1","data":{"state":"written","history_saved":true,"destination":"12","message":"151"}}
```

| Local outcome | `state` | `history_saved` | `destination` and `message` |
| --- | --- | --- | --- |
| Entire socket write completed and the archive row committed | `"written"` | `true` | Positive decimal strings for the destination conversation and notice archive row |
| Entire socket write completed and archiving failed | `"written"` | `false` | Both `null` |
| Dispatched with an uncertain complete write | `"unconfirmed"` | `false` | Both `null` |

A request can be rejected before dispatch with a correlated error, including `invalid_content`, `stale_scope`, `notice_destination_unavailable`, `notice_busy`, `notice_expired` or `unavailable`. A result confirms only a local outcome. Recipient delivery remains unconfirmed. A dropped socket or missing response can leave the client uncertain even if the row committed. An explicit new request is a new write. Keep the draft on rejection or when the outcome cannot be confirmed. Notice writes create no durable submission to look up or replay.

## Open a peer by nickname

From an active selected conversation on a ready server, `/query Alice` opens the private history or creates an empty one. An independent client makes the same request after a successful `conversation.open`. Use the selected view's server and generation, and one validated nickname:

```json
{"type":"request","id":"query-alice","op":"peer.ensure","params":{"server":"network-a","generation":"view-1","nickname":"Alice"}}
```

```json
{
  "type": "result",
  "id": "query-alice",
  "data": {
    "server": "network-a",
    "conversation": "9007199254741013",
    "kind": "peer",
    "target": "Alice"
  }
}
```

Correlate by request ID. The result has exactly `server`, `conversation`, `kind` and `target`. Keep the request generation locally and check that the same selection and socket are still current before navigating. Use the returned ID in HTTPS history or issue `conversation.open` with a fresh generation. Ensure alone neither selects a new WSS conversation nor sends any IRC line. Repeated opens and an incoming first message for the same address resolve to one history.

Wrong or duplicate fields give `invalid_request`, invalid nickname syntax gives `invalid_content`, and a replaced selection gives `stale_scope`. An unavailable server or store can give `unavailable`. Reopening a saved list entry by ID also works while the server is stopped.

### Open from a channel member

The roster's Message action uses the same operation with the current channel scope. Use the ID of the selected channel, its selected conversation generation, the public roster membership and the row's opaque member token. Use the values returned by your own conversation and member pages:

```json
{"type":"request","id":"message-member","op":"peer.ensure","params":{"server":"network-a","channel":"9007199254741011","generation":"view-1","membership":"8","member":"opaque-member-token"}}
```

```json
{
  "type": "result",
  "id": "message-member",
  "data": {
    "server": "network-a",
    "conversation": "9007199254741013",
    "kind": "peer",
    "target": "Alice"
  }
}
```

These five string fields are the complete member form. The server resolves the nickname from the token and checks selection and current membership before mutation and delivery. A stale, departed or replaced row gives `stale_scope`. Disable the action during a provisional roster refresh. Before navigating, confirm that the captured selection, generation and member token still identify that row. Opening sends neither WHOIS nor chat.

## Send to a peer from another conversation

The browser command `/msg Alice /nick NewName` sends the literal text `/nick NewName` to Alice on the selected server. Keep the body after the nickname separator including any remaining leading or internal spaces.

1. Resolve Alice with the nickname form of `peer.ensure` using the source view's generation. On failure, keep the source draft editable. Discard a late result for a replaced selection.
2. Use the returned peer ID and one new submission ID. Before transmission, persist the destination's pending attempt and the source's reference to it. Preserve an existing destination draft. If the destination has an unresolved send, do not start a second one. A storage failure before transmission leaves the source text editable.
3. Send once to the resolved destination, then open its history or keep an explicit link if the source draft has since changed. For the example above, the send is:

```json
{"type":"request","id":"msg-send","op":"submission.send","params":{"server":"network-a","conversation":"9007199254741013","id":"aa000000000000000000000000000003","text":"/nick NewName"}}
```

After a dropped reply or interrupted navigation, either view can check the destination attempt:

```json
{"type":"request","id":"msg-lookup","op":"submission.get","params":{"server":"network-a","conversation":"9007199254741013","id":"aa000000000000000000000000000003"}}
```

Recovery uses only the saved destination and ID. It never resolves the nickname again or calls send. A missing, failed or unknown lookup retains editable text. A late success cannot clear a newer source edit or overwrite a destination draft.

## Transport and lifecycle

The server accepts masked client text frames, continuation frames and interleaved ping, pong and close controls. Fragmented messages are assembled before application dispatch. The total application message limit is 65536 bytes across all fragments, including JSON whitespace. Binary messages close with status 1003. Invalid framing closes with 1002, invalid UTF-8 with 1007 and oversized messages with 1009. JSON or envelope mistakes receive `invalid_request` on an otherwise valid text transport. Ping payloads, including an empty payload, are echoed in pong frames.

Results and events are sent as unfragmented text messages. One active result can exceed the pending-output budget when the saved catalog is large. Up to 1 MiB of additional framed output may wait behind the active write. A client that exceeds that backlog is disconnected and can reconnect with its last applied conversation position. Revocation checks run before dispatch and before starting each private frame. Bytes already accepted by the transport cannot be recalled. Closed sockets detach their session and conversation observers and do not stop IRC workers.

For a normal client shutdown, send a WebSocket close frame with status 1000, read the server's close response and release the transport. The server closes an unresponsive close handshake after the configured `websocket_server_close_timeout_sec`.

## Built-in browser client

Each signed-in live view uses one WSS connection per tab. Server, channel, unread-channel and mention pages follow the account subscription; conversation pages share it with the selected conversation subscription. The initial HTTPS page, older history and exact message links remain available. The browser continues from the rendered page's latest message boundary, applies complete structured batches by stable identity and resumes from its last applied position. It preserves drafts, pending submissions, the visible passage and latest-follow mode during web recovery. Navigating away closes subscriptions; returning through the page cache resumes them.

The browser keeps web reconnect progress separate from IRC connection and collection state. After a failed transport it checks `GET /session` (204 for a current session, 401 otherwise), with a bounded request deadline. A rejected session ends reconnection until sign-in. Connected live views perform no periodic HTTP update reads. Saved server forms refresh over HTTPS only when their account edit token changes. A refresh retries at most twice after its first failure, then offers an explicit retry while preserving unsaved values. Mention views retain their selected older-page boundary on reconnect. The composer and saved-submission lookup use WSS on that same connection. Visible read acknowledgements use `conversation.read` on the same socket. Signed-in HTTPS actions are also available. A failed pending-submission lookup has the same bounded retry budget and then offers a manual result check, retaining its text and ID without another send.

## Independent client

The standard-library client in [Test/wss_client.py](../Test/wss_client.py) prompts for the password, signs in over HTTPS, opens WSS, submits concurrent discovery requests, matches responses by ID, checks a typed unknown-operation error and closes normally:

```text
python -B Test/wss_client.py https://localhost:44444 --user-id owner
```

For a local certificate issued by a private CA, add `--ca-file <ca.pem>`. Add `--account` to follow account state, unread counts and mentions, alone or alongside a conversation. Add `--mentions-before <message-id>` to follow an older mention page. Add `--server <key> --conversation <id> --position-file <position.json>` to apply a history snapshot and live batches by stable identity, print their envelopes and save the last applied position. Interrupt the client, receive more IRC messages, then run the same command again to sign in and resume. The position file contains no session cookie. Its conversation identifiers should still be treated as private local data. The `Conversation` helper demonstrates applying whole batches; an application retaining rendered history must persist that history consistently with its position.

Run `Test/http_connections.py` against the application for real TLS listener coverage. Build `Test/WebSocketCheck.vcxproj`, then run `Test/conversation_wss.py <executable> --native-check <WebSocketCheck.exe>` for deterministic held-write paging/revocation checks and real TLS history, state and restart recovery. Run `Test/account_wss.py <executable>` for same-socket catalog/status, atomic unread/mention pages, cross-tab reads and reconnects. Run `Test/submission_wss.py <executable>` for sends and lost-result recovery, and `Test/read_wss.py <executable>` for read ownership/order and the worked example below. No browser page is required.

## Worked independent example

[api_worked_example.py](../Test/api_worked_example.py) uses only the operations in this reference and the standard-library client. It signs in, discovers a saved conversation (the first by default), opens account/history subscriptions, sends one saved attempt, looks it up until settled, displays a live peer reply, acknowledges the displayed end and reconnects with its applied position. It also checks a typed unknown-operation response.

```text
python -B Test/api_worked_example.py https://localhost:44444 --user-id owner --ca-file ca.pem --state-directory private-client-state
```

Choose a conversation with `--server <key> --conversation <id>` when needed. From an independent IRC peer in that channel, send `Reply to the API example` after receiving `Hello from the API example`. The script then reads the displayed end, disconnects briefly and resumes. Use `--resume-delay <seconds> --resume-text "expected offline reply"` to arrange missed messages during that interval. The script prints structured entries and each completed step, but no session cookie or password. Its TLS context validates the supplied CA and hostname.

The private state directory stores exact attempt ID/text and atomically stores applied messages, submission/gap records and their continuation position together. Keep it across interrupted runs: a subsequent invocation looks up the stored attempt and never sends it again. An absent, pending, failed or unknown result keeps that local state for the user's explicit decision. A new intended send uses a separate state directory. `--password-stdin` is available for a parent process to pass one password line through stdin instead of an interactive prompt; do not place passwords in arguments. The TLS fixture runs this exact program, recovers 53 offline entries over multiple batches, then runs it again to verify that its saved attempt is not retransmitted.

## Private member lookup

Member pages add an opaque "member" token to each row. It remains stable through
role-only updates and changes when a nickname is renamed or replaced. Do not
construct tokens from nicknames or retain them across membership replacement.

After opening a conversation and its members scope, explicitly request a lookup:

~~~json
{"type":"request","id":"lookup-1","op":"members.whois","params":{"server":"server-key","channel":"12","generation":"view-1","membership":"3","member":"opaque-token"}}
~~~

The server resolves the token to the current server spelling. Clients cannot
supply a nickname, IRC command, server selector, mask or target list. Success uses
the normal result envelope. Its data repeats server, channel, generation,
membership and member, and supplies a whois object with nickname,
username, hostname and realname. Optional server, account and away
fields are omitted when the IRC server did not provide them. Values are text.

For example, the successful response uses the same request ID and public scope:

~~~json
{"type":"result","id":"lookup-1","data":{"server":"server-key","channel":"12","generation":"view-1","membership":"3","member":"opaque-token","whois":{"nickname":"Peer","username":"peer","hostname":"example.invalid","realname":"Peer Name","server":"irc.example.invalid","account":"peer-account","away":"Back later"}}}
~~~

All identity strings are server-provided text. Missing optional fields are omitted
rather than returned as null or empty placeholders.

Only the initiating socket receives the result. The lookup is not stored in the
archive or included in account/conversation broadcasts. Revalidate the scope and
member token before displaying it. Clear private UI state on a different
selection, rename, departure, logout or connection replacement; never persist it
in browser storage or automatically retry after reconnect.

Each socket and IRC connection permits one outstanding lookup and a one-second
minimum interval, without a waiting queue. The deadline is eight seconds from
acceptance, including worker and output delays. Replies are limited to 32 lines
and 8 KiB, and the serialized result envelope is limited to 8 KiB.

Fixed error codes are whois_busy, whois_rate_limited,
whois_startup_overlap, whois_draining, whois_stale, whois_refused,
whois_not_found, whois_timeout and whois_overflow. Malformed parameters use
invalid_request. An unfinished unlabelled query blocks same-nickname retries
until its 318 terminator or connection close, including after nickname reuse.
At 32 retained streams, new unlabelled queries are refused.

### Lookup scope and provisional roster refresh

The membership in member pages and lookup envelopes is the account's public
roster generation. It is separate from the IRC worker's local join identifier.
A client must echo the public value supplied by its member snapshot; it must not
infer an IRC join identifier or reuse one from another connection.

A same-scope roster change is provisional until its replacement snapshot arrives.
Keep the selected token and displayed details during an unrelated JOIN or
role-only refresh. If a lookup finishes meanwhile, withhold its new result until
the replacement confirms that exact token. A confirmed token loss, unavailable
roster, membership/generation change or connection loss still clears it. Waiting
for that confirmation does not extend the lookup deadline.

Known unfinished startup WHOIS streams exclude only overlapping nicknames.
Unknown masks or unresolvable selectors require a connection-wide plain
attribution gate. Startup PRIVMSG and other targeted feedback without an
unambiguous terminator exclude the same target from plain lookups until connection
close. Their unlabelled generic errors retain the ordinary feedback path;
uniquely labelled lookups can remain independent.

Every unfinished plain scope retains bounded immutable aliases from its original
and later supported CASEMAPPING values. Overlap checks and late reply redaction
use those aliases even after a narrower fold. An identifiable target excludes
only overlapping nicknames; genuinely unknown masks/selectors and the 32-stream
capacity require a connection-wide plain gate. Labelled lookups remain independent.
Deadline expiry uses whois_timeout whichever completion, roster
wake-up or output dispatch observes it first; whois_stale denotes real scope loss.

## Composer nickname control

A 0.9 composer interprets an initial ASCII slash. Command names are ASCII case-insensitive.
Use `/nick NewNick` to rename on the selected server and `//nick Alice` to send
the literal chat text `/nick Alice`. Embedded slashes remain text. Unknown commands,
extra arguments and invalid nicknames leave the draft editable without an IRC write.
Existing `submission.send` and HTTPS `POST /send` continue to treat plain text literally.

After `conversation.open`, issue `irc.nick` with exactly three string fields:

```json
{"type":"request","id":"rename-1","op":"irc.nick","params":{"server":"network-a","generation":"view-1","nickname":"NewNick"}}
{"type":"result","id":"rename-1","data":{"server":"network-a","generation":"view-1","state":"confirmed"}}
```

The server and generation must equal the socket selection. The command is server-wide
and works after leaving the channel. IRC must have completed registration, configured
identification and startup commands. Validate one UTF-8 nickname without lists, masks,
userhost/server selectors or protocol/CTCP delimiters. The NICK line including CRLF must
fit 512 bytes. IRCv3 labels use the existing transport's separate tag framing.

There is one outstanding interactive control per IRC connection and no waiting control
queue. Results use `confirmed`, `refused`, `busy`, `unavailable`, `stale` or `unconfirmed`.
Confirmation requires the matching own NICK event; a write never confirms. The eight-second
deadline includes dispatch delay. After a plain-IRC timeout, ambiguous same-command replies
cannot confirm another request in that attempt. Startup overlap also prevents plain attribution.
Control labels are separate from submission and WHOIS labels.

Malformed fields return `invalid_request`, invalid text `invalid_content`, a mismatched
selection `stale_scope`, a busy socket `control_busy`, and an unready connection `unavailable`.
Still-authenticated clients in the same view receive fixed uncertainty feedback on IRC loss.
View replacement and revocation retire queued commands before dispatch and discard stale
private results. Results never enter chat history. Retain drafts on refusal or uncertainty,
never replay controls after reconnect, and clear only the confirmed submitted draft revision.
A runtime rename does not edit the saved profile nickname used on the next connection.

## Away control

`irc.away` uses the same selection, readiness, request correlation, single connection slot,
deadline, privacy and recovery rules as `irc.nick`. Supply exactly the string fields
`server`, `generation` and `reason`. A nonempty UTF-8 reason is one trailing IRC parameter;
internal spaces are preserved. An empty reason emits parameterless `AWAY`. Reject NUL,
CR, LF, raw CTCP delimiters and a line exceeding 512 bytes including CRLF.

The composer accepts `/away Back after lunch` and bare `/away` to return. Matching `306`
and `305` replies confirm set and clear respectively. An attributable refusal returns
`refused`; silence or ambiguous late replies produce `unconfirmed`. Neither a successful
write nor an unrelated numeric establishes away state. The requester sees fixed set/clear
feedback. No away reason is stored in chat history. State affects only that IRC connection:
it does not edit saved settings or replay on reconnect, and other servers remain independent.

## Action submissions and composer recovery

`submission.action` takes exactly the same four string parameters as `submission.send`:
`server`, `conversation`, `id` and `text`. Its text is the nonempty plain ACTION body, without
CTCP framing. Validate UTF-8 and reject NUL, CR, LF and SOH before adding one canonical
SOH + `ACTION ` + body + SOH wrapper. The resulting PRIVMSG including its target, protocol
framing and CRLF must fit 512 bytes. For `#send` the maximum body is 486 UTF-8 bytes.

Only this typed operation introduces the wrapper. Plain WSS and HTTPS sends still reject
raw SOH. The canonical payload is the durable submission text, conflict identity, archive
text and exact echo key. Sending plain text and an action with the same ID and body
therefore conflicts. Results and conversation changes expose the canonical text through
the existing fields. Existing ACTION presentation
renders both live and reloaded history.

A composer interprets `/me waves hello` as an action body `waves hello`, preserving its
internal spaces. It saves the original input, operation and submission ID before sending.
On lost replies or reconnection it calls `submission.get` only, decodes a canonical ACTION
as `/me body` for recovery display and never resubmits. Failed/unknown action recovery keeps
that editable input. Plain slash-prefixed recovery text is escaped for composer editing,
while pending older plain attempts keep their original operation semantics. A successful
result clears only the submitted draft revision; a newer edit remains untouched.

### Retired controls and transport loss

Closing a WebSocket invalidates queued controls immediately, including while its close
frame waits behind another write. Readiness and the accepted IRC attempt come from one
connection snapshot. Both IRC queue scans preserve a pending chat response barrier.

Retain at most 32 retired control evidence records per attempt. An uncertain nickname
request records its target and recipient; unrelated nickname targets remain usable. A
matching startup target or indistinguishable retired retry returns `unconfirmed` without
another IRC write. Capacity exhaustion also refuses before writing. A fresh connection
starts with no retired evidence. AWAY set (`306`) and clear (`305`) have separate positive
evidence, so an uncertain set still permits a confirmed clear. Shared `461 AWAY` or
`FAIL AWAY` refusals require no competing startup or retired AWAY request unless an exact
control label attributes them. A unique plain `FAIL AWAY` is an explicit refusal.

On labeled connections, an exact labeled own NICK confirms directly. A separate matching
ACK (or labeled batch terminator) can accompany an untagged authoritative own NICK; both
pieces are required. ACK alone, a retired label or an unrelated event never confirms.
The eight-second deadline applies before accepting either piece or completing a batch.

If WSS disappears during a control, the browser immediately shows command uncertainty,
keeps its draft, and reconnects without replaying the command. Recovery of slash-prefixed
chat always restores literal composer intent through `//`, including failed escaped sends,
plain API sends and older pending attempts without an operation field.

### Exact ACTION and draft recovery

ACTION body bytes after the single composer command separator are retained, including
leading and internal spaces. A delayed recovery lookup applies only while the view and
draft revision that requested it remain current. An untouched pending plain draft with
no recorded operation is normalized to literal composer text when retained after lookup;
newer edits are never changed. New attempts always save their operation explicitly.

Own echoes may use a case-insensitive ACTION command or omit the final SOH, as supported
by the existing ACTION parser. Only these valid spelling/framing variants normalize to
the same canonical payload for echo reconciliation. The body remains byte-exact, and the
account, server, destination, active attempt and reserved send order retain their existing
guards. Different, malformed or rewritten bodies are not guessed as earlier submissions.

### Exact labeled echo identity

A negotiated direct label or labeled batch on an own channel echo can identify its
reserved submission even when the server changes the body. Decode only the current
attempt label format, verify its catalog conversation ID in the owning account, and match
the existing echo reservation by user, server, conversation, attempt and submission ID.
Keep the original canonical archive text and consume that reservation once. Unknown,
foreign-target and retired-attempt labels cannot fall back to a different text-only
reservation. Replaying a consumed exact label cannot insert another message or revision. Untagged echoes retain the exact-body/narrow ACTION-equivalence rules.

An untagged NICK event on a labeled connection still requires an unambiguous startup
target before it can be paired with ACK. An exact labeled own NICK remains authoritative.
Startup `AWAY :` is a clear just like parameterless AWAY. Confirmed own renames move both
active AWAY recipient evidence and retired recipient records together, preserving safe
set/clear confirmation while withholding ambiguous shared refusals.

### Channel topic control

The channel conversation state also publishes
`controls:{"available":true,"join":"opaque-token"}`.
The token changes for every confirmed own JOIN and is null while no live join is
available. It is independent of roster readiness. It is an invalidation token,
not authorization; use the authenticated session and selected view.

```json
{"type":"request","id":"topic-1","op":"channel.topic","params":{"server":"network-a","channel":"9007199254741011","generation":"view-1","join":"opaque-token","text":"A topic with spaces"}}
```

An explicit empty text clears the topic. The operation shares the connection's
single interactive-control slot and eight-second deadline with Nick and Away.
The result echoes server, channel, generation and join, plus the existing
confirmed/refused/busy/stale/unavailable/unconfirmed state. An accepted write
does not confirm a topic; display changes arrive on the normal authoritative
topic stream. Stale join tokens cannot cross leave/rejoin even without a roster.
No control becomes a chat submission, and reconnect never replays it.

An unchanged topic already known on the current join returns `unchanged` without
an IRC write; this reports a local no-op, not a new server confirmation. A topic
exceeding a valid advertised `TOPICLEN` is refused before writing, with a fixed
`detail` explaining the byte limit. The editor retains unsaved text across WSS
replacement and requires a new Save under the current join/view binding.

IRCv3 label tag bytes use their separate allowance: client tag data is at most
4094 bytes, while the command including CRLF remains at most 512 bytes.
[Message tag limits](https://ircv3.net/specs/extensions/message-tags#size-limit),
[TOPICLEN](https://modern.ircdocs.horse/#topiclen-parameter).

On plain IRC, a same-channel chat write waits for the active channel control to
settle. A uniquely owned `482` settles the control even if chat is queued.
`403`/`442` shared with unresolved or retired control evidence leave chat
uncertain; a following PONG cannot turn that uncertainty into `sent`. Exact
labeled feedback and positive echo evidence retain their existing meanings.

Composer command bodies preserve valid Unicode line and paragraph separators
(U+2028 and U+2029), including when restoring an ACTION as editable `/me` input.

### Channel member roles

`members.open` and member pages include `role_modes`, a string containing the
supported `v` and/or `o` modes from effective PREFIX. This describes available
operations, not the local user's permission or a member's complete roles.

```json
{"type":"request","id":"role-1","op":"channel.role","params":{"server":"network-a","channel":"9007199254741011","generation":"view-1","join":"opaque-token","membership":"8","member":"opaque-member-token","mode":"+o"}}
```

Allow exactly `+v`, `-v`, `+o` and `-o`. A row action and `/mode +o nickname`
resolve the same current member token; callers cannot supply a raw nickname to
this operation. The worker rechecks the live join, roster identity, mapping and
availability before dispatch. Rename, departure or replacement invalidates an
old member. The request emits one `MODE #channel +o nickname` in that order.
Only matching authoritative MODE evidence confirms the action and changes the
roster. A refusal leaves the roster intact. Results also echo `membership`,
`member` and the resolved `nickname`; WHOIS retains its independent state.

A role already known to have the requested state returns `unchanged` locally
without a MODE write or retired request. Positive NAMES/MODE evidence establishes
presence; absence needs authoritative role knowledge, including complete
multi-prefix NAMES or an explicit removal. An omitted lower prefix alone is not
negative evidence. Standard `441` refusals match both target nick and channel,
for plain replies and exact labels. [MODE replies](https://www.rfc-editor.org/rfc/rfc2812.html#section-3.2.3).

### Invite to the selected channel

```json
{"type":"request","id":"invite-1","op":"channel.invite","params":{"server":"network-a","channel":"9007199254741011","generation":"view-1","join":"opaque-token","nickname":"Visitor"}}
```

One validated external nickname is sufficient; no roster or WHOIS lookup is
required. The worker emits `INVITE Visitor #channel` and confirms only a matching
341 for the recipient, invitee and channel. Attributable refusal leaves the field
or composer draft editable. Startup/retired feedback and wrong recipients or
arguments cannot complete a newer invite. An accepted invite never inserts a
member: only a later authoritative JOIN changes the roster. The connection's
interactive-control slot, deadline and no-replay policy also apply here.

### Kick a current member

`channel.kick` uses the selected channel's live join, public roster membership
and opaque member token, with an optional `reason` string. It accepts no raw
nickname and starts no WHOIS lookup.

```json
{"type":"request","id":"kick-1","op":"channel.kick","params":{"server":"network-a","channel":"9007199254741011","generation":"view-1","join":"opaque-token","membership":"8","member":"opaque-member-token","reason":"Please follow the channel rules"}}
```

The worker rechecks the current member and join before writing
`KICK #channel nickname :reason`. An omitted or empty reason emits
`KICK #channel nickname`. The built-in member action and `/kick nick [reason]`
both require a confirmation dialog naming the channel and target. Cancel writes
nothing. A rename, nickname reuse, rejoin or lost live binding invalidates the
confirmation. Refusal retains the reason for that member, and a newer composer
draft is never cleared by an older reply.

Only a matching own KICK event confirms the request; the authoritative event
removes the member. Plain replies require unique attribution, and labeled replies
also match recipient and target arguments. A target-and-channel `441` is a
refusal even if the target's PART arrived first. A confirmed self-kick can deliver
its result after its member and join scopes disappear. Results echo the same
channel, join, membership, member and resolved nickname as role operations.
Unconfirmed controls are never replayed.

### Control reply ownership

Plain INVITE and WHOIS requests for the same nickname cannot overlap on the wire:
`401` carries no command or channel identifier. An active lookup makes the
invite busy; startup or retired lookup evidence leaves it unconfirmed without a
write. Conversely, an active or retired invite prevents a new plain lookup for
that nickname with `whois_draining`. Distinct nicknames and exact IRCv3 labels
retain independent ownership. A possible shared plain refusal cannot settle
either request or expose WHOIS error text.

After a member control has been written, result correlation retains its original
recipient, command, target, attempt and deadline through intervening PING or
membership events. Session and selected-view authorization still apply. A prior
PART does not hide a matching 441, and an untagged own KICK can be confirmed by its
matching labeled ACK or batch end. The full live member/join check remains
mandatory before any write. A standard 443 is compared with competing INVITE
evidence for that invitee and channel; an unrelated retired TOPIC cannot own it.
See [INVITE replies](https://modern.ircdocs.horse/#invite-message).
