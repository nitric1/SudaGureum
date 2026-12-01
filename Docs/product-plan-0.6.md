# SudaGureum 0.6 product plan

## Product goal

A maintainer can edit the sign-in page or the conversation stylesheet in an installed copy of SudaGureum, restart the service and see the change in the browser using the same executable. Users continue to sign in at their existing address, follow saved message links and receive live IRC updates.

## Serving and deployment

Set `web_path` in the configuration file passed to `--config`. It names the directory that contains `templates/` and `static/`. The built-in HTTPS server reads the files directly from that location at startup. An operator can point the service at the release's web files wherever they are installed. A developer launching from the repository root can use the checkout directly with the following setting.

```ini
web_path=./Web
```

Relative paths use the process working directory, as with `data_path`. An absolute path works from any working directory. When upgrading from 0.5, add `web_path` to the existing configuration and select the web files for the new release.

| Resource | Source | Delivery |
| --- | --- | --- |
| Sign-in, server management, channel lists, unread views, mentions and conversation history | Mustache pages and reusable fragments in `templates/` under `web_path` | HTTPS renders HTML with the data available to the current request. |
| Browser scripts and conversation styling | JavaScript and CSS files in `static/` under `web_path` | Four registered HTTPS URLs serve the files with their existing access rules. |
| Live messages, send outcomes, read state and notifications | The existing browser client and conversation service | The browser uses the [0.5 WSS API](conversation-api.md) at `/ws` on the same origin. |

This design gives operators one service to run and maintainers ordinary web files to edit. The release requires a restart to load edits. Existing configuration paths, account setup and archive formats keep their 0.5 behavior.

## Acceptance criteria

1. **Edit a screen through the configured directory.** Set an absolute `web_path` to a directory outside the executable directory. Edit its `templates/login.mustache` and `static/history.css`, restart the same executable from another working directory and observe both edits at the usual browser URLs. Switch `web_path` to a second directory with a different heading and verify that restarting selects it. A missing setting or required file produces a startup diagnostic identifying the setting or file.
2. **Preserve access and privacy.** A signed-out browser can sign in and fetch `/live.js`. Requests to `/channels.js`, `/history.js` and `/history.css` require a valid session. The template source is private. Signing out or reaching session expiry revokes access to the protected resources and live data.
3. **Manage servers and channels.** Open two servers with identically named channels, edit a server, join or leave a channel and follow an unread mention to its message. New or refreshed rows carry the same controls and destinations as the corresponding rows on a fresh page. An update preserves an in-progress edit.
4. **Read and reply.** Open a saved history link, page back, return to the live end and send a message. Text containing quotes, ampersands and angle brackets displays literally on first load and after a live update. A browser disconnect preserves the draft and reconnects without duplicating a send. The independent API client can complete the same documented conversation flow.

The [implementation plan](implementation-plan-0.6.md) maps these checks to the existing routes and fixtures.
