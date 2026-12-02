# SudaGureum 0.10 implementation plan

**Draft for review.** Deliver the [product requirements W1–W6](product-plan-0.10.md) as a replaceable 0.9 web resource directory. The [approved prototype](design-0.10.html) is the visual reference only. Its room fixtures, preview controls, local send echo and typing timers have no production counterpart.

## Integration contract

- `WebTemplates.cpp::RequiredTemplates` defines the complete partial registry. `WebAssets.cpp::WebAssetRoutes` serves only `live.js`, `channels.js`, `history.js` and `history.css`. Preserve those paths, file names, session checks and script loading order. The service loads the selected `web_path` at startup. Keep shared markup in registered partials and scope the stylesheet link to the history template.
- `WebHistoryRoutes.cpp::channelHistory` permits same-origin CSS on successful history responses. The Channels, Unread, Mention and Server route handlers omit `style-src` and set `default-src 'none'`. `WebResponses.cpp` gives login and generic responses the restrictive default, and `/history.css` requires authentication. Use native semantic HTML on these routes. Preserve CSP, escaped Mustache fields, text-only DOM insertion, form actions, CSRF values, secret input handling and session/redirect behavior. No inline style or script workaround.
- `channelListData()` returns flat channel and peer rows and server join forms. `serverIdentityData()` supplies a stable key and disambiguated label. `account.open` and `account.batch` supply servers with nested conversations, connection state and account-wide unread data. `channelHistory()` supplies the selected ID, kind, target and account ID. Use **Account** for the footer. Server settings expose a preferred nickname, and the history view has no authoritative live self-nick. History rows likewise lack a general mention flag. Use a supplied mention ID or exact link target for context and leave unsupported decorations absent. [Catalog render](../SudaGureum/WebChannelRoutes.cpp) · [Server identity](../SudaGureum/WebServerRoutes.cpp) · [Socket contract](conversation-api.md)

The HTTPS compatibility surface includes rendered fragments returned by `/updates`, `/unread`, `/unread-channels/updates` and `/mentions/updates`. Preserve their JSON properties, fragment roots, row IDs, data attributes, links and escaping. Exercise these endpoints directly with authenticated fixtures after changing shared partials. [Existing fragment checks](../Test/web_templates.py)

## Independently deliverable stages

Each stage can contain independently usable feature commits. Split work such as server-group navigation and roster controls when it can be verified separately. Include the callers and relevant checks in each commit. Build from the sources to be committed and exercise the changed behavior through its regular routes. Also check the candidate web resources against the unchanged 0.9 release executable.

1. **Organize native pages and fallback navigation (W2, W6).** Improve `page_open`, login, channels, servers, unread, mentions and feedback/error/redirect templates with landmarks, headings and labeled groups. Keep direct GET links, existing POST forms and progressive enhancement. Preserve keyed join/retry, server profile edits and secret fields, connect/stop/retry, unread-only filtering, mention notifications/paging and logout. Keep the history page usable with its existing presentation. Verify rendered HTML, keyboard form access, failure responses and session boundaries.
2. **Deliver the shared history workspace (W1, W2, W4).** Build the desktop shell in `history.mustache`, its row/list partials and `history.css`. Include a usable in-flow layout at narrow widths until drawers ship. Keep stable navigation URLs and server-rendered fallback lists with server labels. In `channels.js::updateCatalog` reconcile server groups by key, channel/peer subsections by kind, rows by string ID and counts by unread revision. Reuse existing form nodes and entered keys. Handle new peers, duplicate names, server renames and empty groups. A direct visit must work before an account snapshot arrives.

   Keep a single scrollable log, a fixed-in-layout composer, and the existing table/row and submission identities. Present SSR and live rows consistently, with accessible UTC date and full time, wrapped text, actions, links to earlier messages and gap details. Update `history.js` scroll listeners, `atLiveEnd`, `capturePosition`, arrival-button handling and `displayedBoundary` together. Measure against the log's visible rectangle and retain the first visible row and offset across updates. Remove catalog reconciliation's window-scroll compensation. Keep IDs as decimal strings, including above JavaScript's safe integer range.

   Preserve `/history?conversation=<id>&message=<id>#message-<id>`, its exact DOM ID and target highlight, plus `before`, latest and error links. Older and exact-message contexts must never jump to latest or acknowledge a read on open. For a live view, send `conversation.read` only after catch-up with the actual final rendered row visible at the live end in a visible document. Keep read suppression when an overlay covers the log. Use **New messages** while scrolled back. Validate native anchors, two-tab reading, reconnect deduplication and browser Back before this commit.
3. **Present composer and channel state in context (W1, W5, W6).** Put applicable warnings immediately above the composer. Subscribe to existing `sudagureum:account`, conversation deliveries and web transport lifecycle. Match account state by selected server key and conversation state by current selection/generation. Agreement on IRC readiness and the existing `state.send.available` gate permits ordinary sends. Preserve `updateSend()`'s distinct slash-command, member-control, pending and session gates. Keep the draft editable for recovery and valid 0.9 commands. Verify the composer warnings in their own commit. When relocating channel Details or member actions, keep each interaction reachable and include its forms, handlers and checks together.

   | Input from 0.9 | Browser behavior |
   | --- | --- |
   | IRC `connecting` | Show `Connecting to <server>…` Block ordinary send. |
   | IRC `stopped`, `waiting_to_retry`, `needs_attention` | Show `Disconnected from <server>.` Retain the specific diagnostic and existing server/retry access. |
   | Channel `membership.state = archived` | Show `You left <channel>. Rejoin to send messages.` Keep the optional-key rejoin form, saved log and gaps. Append this warning if a server warning also applies. |
   | Joined, joining, refused, leaving or membership stopped | Apply actual send availability, membership reason, topic freshness and control eligibility. Connected plus send-unavailable alone proves neither departure nor disconnection. Preserve explicit refusal and failure messages. |
   | Missing initial data, web socket lost, expired session or renewed selection | Use checking, web reconnect or sign-in feedback as appropriate. Retire stale readiness and roster controls. Reconcile fresh account and conversation snapshots. Keep collection status derived from channel data. |

   Place WHOIS, Message and moderation actions on current roster rows. Maintain member tokens, generation checks, nickname completion, confirmations and permission feedback. DMs have server-scoped replies and shared send/recovery behavior. Preserve `SudaGureumDraft:0.9:` session keys, account/server/kind/ID scope, pending submission IDs and newer edits. Exercise `/query`, `/msg`, `/me`, `//`, nickname/away, channel commands, failure/unknown outcomes and explicit recovery. Never auto-replay on reconnect.
4. **Deliver accessible mobile drawers (W3, W4, W6).** At the prototype's 760px breakpoint, progressively enhance navigation and the eligible channel roster into opposing drawers. Provide one active drawer, named triggers, expanded state, background isolation, focus containment/return, Escape and backdrop dismissal. Collapse the related toggle when the roster is unavailable. Handle rotation, keyboard viewport changes and a removed opener. Keep desktop roster collapse, topic/details access, the completion popup and composer usable. Verify that closing a drawer restores the log position and read eligibility, and that hidden or covered history cannot advance the read boundary.

## Verification for implementation

Run checks from the candidate checkout. Use Python, OpenSSL, Node with Playwright, and an installed Chrome for browser checks. On Windows launch the service **only** at `N:\AppN\SudaGureum\x64\Release\SudaGureum.exe`. Use the existing 0.9 binary, stop the service before replacing a binary, and leave the last tested executable there. Direct fixture/temp roots, browser profiles, screenshots and logs into a fresh `%TEMP%\SudaGureum\0.10\<task>\<run-id>\` per run. Use disposable accounts, local IRC fixtures and fixture archives.

Run the following in a fresh PowerShell session for each task. Pass the resolved run directory to QA. Close the session when finished.

```powershell
$runId = [guid]::NewGuid().ToString('N')
$runDir = Join-Path $env:TEMP "SudaGureum/0.10/workspace-qa/$runId"
New-Item -ItemType Directory -Path $runDir -ErrorAction Stop | Out-Null
$env:TEMP = $runDir
$env:TMP = $runDir
$env:TMPDIR = $runDir
$service = 'N:\AppN\SudaGureum\x64\Release\SudaGureum.exe'
# Native routes and resources
python -B Test/web_templates.py $service
python -B Test/server_status.py $service --browser-channel chrome
# Navigation, scroll, exact targets and cross-tab reading
python -B Test/multiple_servers.py $service --browser-channel chrome
python -B Test/stage3_browser.py $service --browser-channel chrome
python -B Test/channel_unread.py $service --browser-channel chrome
python -B Test/mentions.py $service --browser-channel chrome
# Availability, recovery, private targets and current-member controls
python -B Test/channel_part.py $service --browser-channel chrome
python -B Test/composer_commands.py $service --browser-channel chrome
python -B Test/peer_conversations.py $service --phase msg --browser-channel chrome
python -B Test/stage3_browser.py $service --channel-actions-only --browser-channel chrome
python -B Test/nickname_completion.py $service --browser-channel chrome
```

Update presentation-dependent locators and window-scroll probes to exercise the real controls and log container. Retain exact ID, wire, recovery, read-boundary and CSP assertions. Exercise connecting plus left, disconnected plus left, and healthy state with zero notice height. Interrupt only WSS while IRC stays connected. Verify that no IRC disconnect notice appears, the draft survives, ordinary sends wait for fresh state, and recovery does not replay a send. Cover focus and read suppression with a drawer open. Compare the served workspace with the approved design at desktop width, at 760/761px and on a narrow phone viewport. Inspect channel, DM, archived and empty history, an open drawer, long content and a real reconnect. HTML fixtures and prototype screenshots alone cannot verify browser focus, clipping or reading.

For the compatibility check, start the same binary first with the original `Web` root, then restart with the candidate root against the same populated disposable 0.9 archive. Reopen a bookmarked message, sign in, read and send, and run `python -B Test/account_wss.py $service` and `python -B Test/read_wss.py $service` for independent-client regression. Verify one existing authenticated socket per live page, no new operation or idle polling, no typing traffic or UI, and no schema migration. Roll back by stopping the fixture service, restoring the original web root and restarting the same binary.

**Review boundary.** The two plans await user approval. Implementation, stage checks and served-page visual review follow that approval. Features needing service, database, API or new IRCv3 support belong to a later release.
