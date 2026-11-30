# Conversation API

This reference covers the operations currently delivered for SudaGureum 0.5. Discovery is available now. Conversation history, subscriptions, sends and read acknowledgements remain in later implementation stages.

## Sign in and connect

Submit an HTTPS `POST /login` with an `application/x-www-form-urlencoded` body containing `user_id` and `password`. A successful response is HTTP 303 with a `__Host-SudaGureumSession` cookie. An independent client can use this cookie without loading a page. Never print the cookie or include it in URLs.

Open `wss://<host>:44444/ws` with that cookie. The upgrade requires TLS, GET, HTTP/1.1 and WebSocket version 13. Supply an `Origin` that exactly equals `https://` followed by the request's `Host` header, including its port when present. A browser supplies this automatically when connecting from the same origin. Independent clients must supply it explicitly. Missing or different origins receive HTTP 403. Missing, invalid or revoked sessions receive HTTP 401. Other upgrade paths and query strings receive HTTP 404. Invalid upgrade metadata receives HTTP 400. The server negotiates no extensions or subprotocol.

Sessions have a fixed lifetime of 24 hours after sign-in by default. Activity does not renew them. `web_session_lifetime_sec` changes the lifetime for newly created sessions. Logout, replacement by a successful sign-in using that cookie, expiry and process shutdown close associated sockets. Server-side expiry uses a steady clock and a one-second cleanup timer. Every request and private delivery also checks the deadline, so delayed timer processing cannot extend access. Revocation discards pending application output and aborts the transport promptly. A client may observe EOF without a WebSocket close frame. Sign in again before reconnecting. IRC collection continues independently.

Use a trusted HTTPS certificate. If a reverse proxy is used, preserve the browser's Host and Origin and forward the upgrade to the TLS listener.

## Envelopes and scalar values

Send UTF-8 JSON objects in text messages. Field names and operation names are case-sensitive. Each request has exactly these fields:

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

Unsolicited application events use a distinct form with no request ID:

```json
{"type":"event","event":"event.name","data":{}}
```

Discovery emits no unsolicited events. Clients should route this form separately from correlated replies. Future operations will document event names and payloads.

Archive IDs and revision counters are decimal strings, including values greater than JavaScript's safe integer range. Keep them as strings for identity and transport. No revisions are returned by discovery. Server keys are opaque immutable strings. Never derive server identity from display names, hostnames or channel names.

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

## Transport and lifecycle

The server accepts masked client text frames, continuation frames and interleaved ping, pong and close controls. Fragmented messages are assembled before application dispatch. The total application message limit is 65536 bytes across all fragments, including JSON whitespace. Binary messages close with status 1003. Invalid framing closes with 1002, invalid UTF-8 with 1007 and oversized messages with 1009. JSON or envelope mistakes receive `invalid_request` on an otherwise valid text transport. Ping payloads, including an empty payload, are echoed in pong frames.

Results are sent as unfragmented text messages. One active result can exceed the pending-output budget when the saved catalog is large. Up to 1 MiB of additional framed output may wait behind the active write. A client that exceeds that backlog is disconnected and can reconnect and request discovery again. Revocation checks run before dispatch and before starting each private frame. Bytes already accepted by the transport cannot be recalled. Closed sockets detach their session observers and do not stop IRC workers.

For a normal client shutdown, send a WebSocket close frame with status 1000, read the server's close response and release the transport. The server closes an unresponsive close handshake after the configured `websocket_server_close_timeout_sec`.

## Independent client

The standard-library client in [Test/wss_client.py](../Test/wss_client.py) prompts for the password, signs in over HTTPS, opens WSS, submits concurrent discovery requests, matches responses by ID, checks a typed unknown-operation error and closes normally:

```text
python -B Test/wss_client.py https://localhost:44444 --user-id owner
```

For a local certificate issued by a private CA, add `--ca-file <ca.pem>`. The client never prints the session cookie. The worked discovery transcript uses only the contract above. The remaining conversation operations will extend this example as they become available.

Run `Test/http_connections.py` against the application for real TLS listener coverage. Build and run `Test/WebSocketCheck.vcxproj` for incremental frame parsing, bounded in-process input and deterministic session-revocation checks. No browser page is required for either client.
