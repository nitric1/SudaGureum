# Conversation API

This reference covers the operations currently delivered for SudaGureum 0.5. Discovery, account status and conversation history subscriptions are available. Sends and read acknowledgements remain in later implementation stages.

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
| `unavailable` | The catalog could not be read. | Retry while the session remains valid. |
| `conversation_not_found` | The server/channel pair is outside this account's saved catalog. | Refresh discovery and preserve the owning server key. |

Unsolicited application events use a distinct form with no request ID:

```json
{"type":"event","event":"event.name","data":{}}
```

Discovery emits no unsolicited events. Conversation subscriptions emit `conversation.batch`, and account subscriptions emit `account.batch`. Clients should route events separately from correlated replies.

Archive IDs and revision counters are decimal strings, including values greater than JavaScript's safe integer range. Keep them as strings for identity and transport. No revisions are returned by discovery. Server keys and process epochs are opaque strings. Never derive server identity from display names, hostnames or channel names.

## List servers and channels

`catalog.list` returns the signed-in account's saved catalog:

```json
{
  "type":"result",
  "id":"catalog-1",
  "data":{
    "servers":[
      {"key":"network-a","name":"Work","channels":[{"id":"9007199254741011","name":"#dev"}]},
      {"key":"network-b","name":"Community","channels":[{"id":"9007199254741012","name":"#dev"}]}
    ]
  }
}
```

Each server exposes only its stable `key`, display `name` and saved `channels`. Each channel exposes only its archive `id` and display `name`. Saved channels remain discoverable while their server is stopped or their membership is archived. A result is a snapshot taken for that request. Request discovery again to refresh it.

Two channels named `#dev` on different servers remain distinct. Preserve each owning server key with its channel ID. Credentials, channel keys, startup commands, account identifiers and editor settings are excluded. The catalog does not grant authority for later writes.

## Follow the account catalog and connection state

Install one account subscription per socket, independently of its selected conversation:

```json
{"type":"request","id":"account-1","op":"account.open","params":{"generation":"account-view-1"}}
```

`generation` is a nonempty string of at most 256 UTF-8 bytes. Extra or duplicate parameters receive `invalid_request` and preserve the previous subscription. A successful open replaces only the account subscription and returns current state, including after reconnect when the conversation has no missed entries. An `unavailable` result detaches the account subscription; reopen to retry.

The result and `account.batch` event data share this shape:

```json
{"generation":"account-view-1","epoch":"opaque-process-epoch","revision":"1","state":{"servers":[{"key":"network-a","name":"Work","label":"Work","edit_revision":"opaque-edit-token","desired_connection":true,"connection":{"state":"connected","diagnostic":"","retry_eligible":false,"retry_token":""},"channels":[{"id":"9007199254741011","name":"#dev","desired_membership":true,"membership":{"state":"joined","reason":""}}]}]}}
```

Replace the complete `state` after applying a batch. Preserve server keys and channel IDs. `name` is the saved display name; `label` disambiguates duplicate names as on the Servers page. Channel membership uses the conversation state names. Connection state is `stopped`, `connecting`, `connected`, `waiting_to_retry` or `needs_attention`; `diagnostic` is public plain text. Retry eligibility and its opaque `retry_token` can populate the existing authenticated HTTPS `/server/retry` form, which still requires CSRF protection. They are not authorization. Automatic retry timing is not exposed by the existing Servers view.

`edit_revision` changes when saved connection settings are accepted, even if connection status stays unchanged. It only invalidates a cached editor snapshot: fetch saved values through the signed-in HTTPS settings flow and preserve its concurrent-edit checks and unsaved form values. The token can change after a process restart. Passwords, channel keys, startup commands, saved endpoint/nickname editor values and credential revisions are excluded from the account stream. Duplicate-name labels may include the endpoint used for disambiguation, as on the existing Servers page.

Discard a mismatched generation. Within one subscription and epoch, ignore revisions no greater than the last applied revision. Revisions order complete deliveries, not individual profile edits, and restart at `1` on each successful open. Use a new generation for every open/reconnect. Account state is resnapshotted on changes, so coalescing may omit intermediate states while retaining current state. Registration, worker failures, retries, stops, joins, profile additions and edits wake the subscription without chat traffic. Unchanged state produces no periodic events. Account and conversation delivery share one bounded transport and take turns during conversation recovery. Closing or revoking the socket detaches both subscriptions.

## Open and follow a conversation

Use one selected conversation per socket. Supply the exact owning server key and decimal channel ID from discovery, and a client-chosen nonempty `generation` string (up to 256 bytes):

```json
{"type":"request","id":"open-1","op":"conversation.open","params":{"server":"network-a","channel":"9007199254741011","generation":"view-1"}}
```

The result's `data`, and subsequent `conversation.batch` event `data`, share this form:

```json
{"server":"network-a","channel":"9007199254741011","generation":"view-1","mode":"snapshot","history":"recent","reset":null,"more":false,"entries":[{"id":"9007199254741020","timestamp":"1796000000000","sender":"Alice","kind":"message","direction":"incoming","text":"Hello"}],"position":{"server":"network-a","channel":"9007199254741011","epoch":"opaque-process-epoch","message":"9007199254741020","submission":"12","gap":"0","send":"2"},"state":{"topic":{"text":null,"state":"waiting","revision":"0"},"membership":{"state":"joined","reason":""},"send":{"available":true,"feedback":""},"collection":{"state":"collecting","more":false,"gaps":[]},"submissions":{"more":false,"changes":[]}}}
```

Without a continuation position, the initial result contains at most 50 recent archived messages in increasing archive ID order. Subsequent events contain at most 50 later entries, including arrivals committed while the snapshot was read. Entries use stable archive IDs, receipt timestamps as decimal Unix milliseconds, `message` or `notice` kinds, and `incoming` or `outgoing` direction. Text and sender are plain UTF-8 strings, never HTML. IRC action/control text remains in `text` for the client to present. Outgoing entries associated with a submission also expose `submission`, `outcome` and `error`. An empty conversation has message position `"0"`.

Apply a complete batch before advancing its position. A successful open replaces the previous subscription; discard any event whose generation differs from the selected view. Invalid requests and unknown conversations preserve the current subscription. If a valid open fails with `unavailable`, reopen the selected conversation: the server detaches its subscription. Saved history is available for stopped or archived memberships. Opening a conversation does not mark it read.

`catalog.list` accepts no params. `conversation.open` requires the three string fields above and accepts an optional `position` object described below; duplicate or unknown fields are invalid. Server keys are limited only by the transport request bound. The server registers interest before reading, drains committed entries after the snapshot boundary, and serializes results and events on the connection. A notification only schedules work outside IRC and archive locks. Notifications coalesce while delivery waits.

Every conversation batch also includes `state` and additional position fields:

```json
{"state":{"topic":{"text":"Work","state":"current","revision":"1"},"membership":{"state":"joined","reason":""},"send":{"available":true,"feedback":""},"collection":{"state":"collecting","more":false,"gaps":[]},"submissions":{"more":false,"changes":[]}},"position":{"message":"9007199254741020","submission":"12","gap":"0","send":"2"}}
```

Replace topic, membership, send availability/feedback and collection state on every batch. Topic state is `waiting` (text null), `current`, or `last_known`; an empty current text means no topic. Membership is `joining`, `joined`, `refused`, `leaving`, `archived`, or `stopped`. Collection is `waiting`, `collecting`, `interrupted`, `unknown`, or `absent`. A web transport outage alone creates no IRC collection gap.

Upsert `collection.gaps` by `id`. A gap has decimal string `id` and `after_message`, Unix millisecond `stopped_at`, nullable `resumed_at`, boolean `uncertain_start`, `reason` (`outage` or `planned_absence`) and nullable `left_at`. Subsequent batches repeat the most recent gap so its resume time can be updated in place. A batch contains at most 100 gaps; `more` continues in following batches.

Upsert `submissions.changes` by submission `id`. Each record includes `text`, `state` (`pending`, `awaiting_feedback`, `sent`, `failed`, `unknown`), `sender`, nullable archived `message` ID and `error`. Repeated records can reflect changes to an already rendered outgoing entry. Changes may overlap; the latest delivered record wins. At most 50 submission changes appear per batch. Outcomes from the HTTPS send form are included even when no chat message was archived.

Positions include the durable submission change revision (`submission`), last collection gap (`gap`), and process-local send change revision (`send`). These are progress markers, not counts. Initial opens include up to 50 recent unsettled/error submissions and the latest 100 collection gaps, with current high-water marks; they do not replay years of past successful sends or gaps. Displayed outgoing entries retain their own outcome context. Older history remains available through HTTPS. Topic, membership, availability, feedback, collection and outcome changes wake the subscription without requiring chat text. Identical idle state does not produce a periodic stream.

## Resume after a disconnect

Save the complete `position` only after applying the entire batch. Include it unchanged in the next open, with a new view generation:

```json
{"type":"request","id":"resume-1","op":"conversation.open","params":{"server":"network-a","channel":"9007199254741011","generation":"view-2","position":{"server":"network-a","channel":"9007199254741011","epoch":"opaque-process-epoch","message":"9007199254741020","submission":"12","gap":"0","send":"2"}}}
```

The position object requires exactly `server`, `channel`, `epoch`, `message`, `submission`, `gap` and `send`, all strings. Counters must be nonnegative decimal values fitting a signed 64-bit integer, except `send`, which fits an unsigned 64-bit integer. Malformed objects receive `invalid_request`. Positions are conversation-specific and are never authority for access.

The first result describes how the position was handled:

| `mode` | `history` | Meaning |
| --- | --- | --- |
| `snapshot` | `recent` | No position was supplied. Replace the displayed recent window. |
| `resumed` | `continued` | The saved message and durable progress were usable. Upsert entries after the saved message ID. |
| `fresh_state` | `continued` | The message boundary is valid, but some other state needs reconciliation. Keep messages and apply the missed entries and current transient state. |
| `fresh_state` | `recent` | The position belongs to another conversation or its message boundary is unavailable. Replace the view with recent history. |

`reset` is null on an ordinary open/resume. A fresh-state result explains the reason: `conversation_mismatch`, `message_boundary_unavailable`, `durable_position_unavailable`, `process_restarted`, or `transient_position_unavailable`. To explicitly reopen current recent history, omit `position`. A fresh-state result already installs the replacement subscription. Current topic, membership, send availability/feedback and collection state are reconciled on every reconnect, even when no messages were missed.

The random process `epoch` changes on restart. `send` and topic revisions are meaningful only within that epoch. A restart resets transient continuity while preserving valid archive message, submission and gap boundaries. Missed messages continue from the saved ID even when transient state resets; saved unfinished submission outcomes are reconciled with their current records. If either durable submission/gap position is invalid, `durable_position_unavailable` takes precedence over an epoch change: clear both cached submissions and gaps and apply the returned bounded current snapshots, while retaining validated messages and continuing from their boundary. All transient state is replaced from the batch as usual.

`more` is true while additional catch-up batches are pending. Apply the initial result and successive `conversation.batch` events until a batch has `more:false`; an empty catch-up returns `more:false` immediately. Events use `mode:"live"`, `history:"continued"` and a null reset. Live changes can continue after catch-up completes. Catch-up reads one bounded batch only when the preceding write completes. A slow socket therefore does not accumulate the entire missed history in memory or block a healthy connection.

Upsert messages by archive ID, submissions by submission ID, and gaps by gap ID. Delivery may overlap when the last received batch was applied but its position was not saved. Apply records before saving the position, so a crash produces harmless replay. A position in the middle of a multi-batch catch-up is resumable. Do not move a saved position forward merely because a request was sent or a frame started arriving.

## Transport and lifecycle

The server accepts masked client text frames, continuation frames and interleaved ping, pong and close controls. Fragmented messages are assembled before application dispatch. The total application message limit is 65536 bytes across all fragments, including JSON whitespace. Binary messages close with status 1003. Invalid framing closes with 1002, invalid UTF-8 with 1007 and oversized messages with 1009. JSON or envelope mistakes receive `invalid_request` on an otherwise valid text transport. Ping payloads, including an empty payload, are echoed in pong frames.

Results and events are sent as unfragmented text messages. One active result can exceed the pending-output budget when the saved catalog is large. Up to 1 MiB of additional framed output may wait behind the active write. A client that exceeds that backlog is disconnected and can reconnect with its last applied conversation position. Revocation checks run before dispatch and before starting each private frame. Bytes already accepted by the transport cannot be recalled. Closed sockets detach their session and conversation observers and do not stop IRC workers.

For a normal client shutdown, send a WebSocket close frame with status 1000, read the server's close response and release the transport. The server closes an unresponsive close handshake after the configured `websocket_server_close_timeout_sec`.

## Independent client

The standard-library client in [Test/wss_client.py](../Test/wss_client.py) prompts for the password, signs in over HTTPS, opens WSS, submits concurrent discovery requests, matches responses by ID, checks a typed unknown-operation error and closes normally:

```text
python -B Test/wss_client.py https://localhost:44444 --user-id owner
```

For a local certificate issued by a private CA, add `--ca-file <ca.pem>`. Add `--account` to follow account state, alone or alongside a conversation. Add `--server <key> --channel <id> --position-file <position.json>` to apply a history snapshot and live batches by stable identity, print their envelopes and save the last applied position. Interrupt the client, receive more IRC messages, then run the same command again to sign in and resume. The position file contains no session cookie. Its conversation identifiers should still be treated as private local data. The `Conversation` helper demonstrates applying whole batches; an application retaining rendered history must persist that history consistently with its position.

Run `Test/http_connections.py` against the application for real TLS listener coverage. Build `Test/WebSocketCheck.vcxproj`, then run `Test/conversation_wss.py <executable> --native-check <WebSocketCheck.exe>` for deterministic held-write paging/revocation checks and real TLS history, state and restart recovery. No browser page is required.
