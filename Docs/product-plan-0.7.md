# SudaGureum 0.7 product plan

## Goal

A maintainer changing a server form, a channel action or a history response should be able to find its HTTP handler and its presentation code without editing application startup. For a user upgrading from 0.6, the same configuration, web directory, account, archive, bookmarks and clients should continue to work.

In 0.6 the service began loading Mustache templates and static files from `web_path`. [Application.cpp](../SudaGureum/Application.cpp) still starts the workers, registers the ordinary HTTP routes, validates forms, selects conversations and builds both full pages and fragments for live updates. Several routes share a view or depend on the same selection rule. Moving those callers together keeps their behavior testable during the refactor. [0.6 product plan](product-plan-0.6.md)

## Requirements and acceptance

| ID | Requirement | How to accept 0.7 |
| --- | --- | --- |
| R1 | HTTP behavior has identifiable owners. Application startup composes the web interface. | Trace every path in the implementation inventory to one registration and its handler. A change to a server row has one view-data builder for the initial page and the returned row fragment. The application builds through both supported manifests. |
| R2 | Operators can use their existing installation and data. | Start 0.6 and 0.7 in turn on the same disposable configuration, web directory and databases. Sign in again, open the same saved message and compare server/channel IDs, read position and submission outcome. The schema is identical. A failed schema check preserves both files. Account setup still works without web files. |
| R3 | HTTPS preserves access rules, response formats and side effects. | Exercise the inventory with valid requests and with the method, session, selector, cursor or form failures applicable to each family. Compare status, headers, bodies and destination with 0.6. A rejected mutation leaves the affected account or conversation state intact. |
| R4 | The built-in browser keeps working with deployed 0.6 web files. | In Chrome, select between identically named channels on two servers, edit a server during an update, follow an unread mention to the exact message, then send and reconnect. Check selection, focused edits, draft recovery, a single IRC send and visible-tab read progress. Edit a partial in a disposable web root and restart. The change appears in the initial page and corresponding HTTPS fragment. |
| R5 | Independent WSS clients and IRC collection keep their lifecycle guarantees. | Sign in and subscribe at `/ws` with the independent client. Resume from a saved cursor and recover a send by ID. Revoke or expire one session with sockets open. Its sockets close, another session works, and IRC messages continue to reach the archive. Stop the process with a connection open and verify a clean exit. [Conversation API](conversation-api.md) |

The release covers route ownership, HTTP conversation selection and the C++ view data shared by existing pages and updates. New screens, frontend separation, protocol or schema revisions, database migration, and changes to the IRC engine or network transport are outside its scope. Operators can return to the 0.6 executable with the same compatible files after stopping the service.

The [implementation plan](implementation-plan-0.7.md) assigns each route to a stage and names the fixtures for these checks.
