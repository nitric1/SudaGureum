# SudaGureum 0.2 product plan

## Product goal

A user catches up on an IRC conversation, replies from the browser, and sees the channel's response on the same page. When the user returns later, both sides of the exchange are in the channel history.

Version 0.2 covers one signed-in user sending ordinary text messages to the configured channel on one IRC server. It builds on the unattended collection, paginated history, and visible collection gaps described in the [0.1 product plan](product-plan-0.1.md).

## User scenarios and requirements

| When | Expected behavior |
| --- | --- |
| Sending a reply | The composer identifies the channel. One submission sends one channel message under the user's current IRC nickname. Repeated clicks while the submission is pending, page refreshes, and automatic updates cannot send it again. |
| Reading a sent message | The sent text appears once in the conversation with its nickname and time, including when the IRC server echoes it back. The same entry is available after refresh, sign-in, and a server restart. |
| Sending is unavailable or fails | The user can keep reading history and editing their draft while IRC is disconnected or waiting to rejoin. The composer explains when sending is unavailable. If a message cannot be sent or IRC rejects it, the page explains the failure and keeps the text available for correction or retry. |
| The outcome is uncertain | If the connection breaks during submission and SudaGureum cannot establish the outcome, the page shows “Send outcome unknown” and retains the text. Reconnecting never resubmits it. The user can check the conversation and decide whether to send it again. |
| Following the conversation | At the latest message, new entries appear automatically in archive order. If the browser temporarily loses contact while IRC collection continues, the page catches up from stored history when contact resumes. Updates preserve text being composed. |
| Reading further back | When the user has scrolled up or opened an earlier page, new arrivals leave the text being read in place. A “New messages” control shows the count and takes the user to the latest conversation on request. |

“Sent” means SudaGureum completed its send to IRC. It makes no claim about receipt by individual participants. Failed submissions and submissions with an unknown outcome must remain distinguishable from sent messages. Both sending and receiving live history require a valid web session.

## Acceptance criteria

Use a local IRC test server, a separate IRC client in the configured channel, and a browser signed in to SudaGureum.

1. **Complete a conversation.** Submit A from the browser and click Send again while it is pending. The other client receives A once under the current nickname. Reply with B from that client. The browser shows A followed by B once each without a refresh. Refresh, sign out and back in, then restart SudaGureum with the same data directory. Both entries remain in order. Run the exchange with and without a server echo of A.
2. **Recover from a failed send.** Type a draft, disconnect IRC, and hold the client outside the channel while it reconnects. The page explains why sending is unavailable, preserves the draft, and still shows stored history. After rejoin, the other client receives the draft only when the user submits it. Have the IRC server reject a subsequent message and verify the failure is visible and the text is available to edit.
3. **Handle an interrupted submission.** Interrupt a send after submission but before its outcome can be established. Verify that the page labels the outcome unknown and retains the text. Restore connectivity and verify that recovery causes no second transmission.
4. **Read without losing position.** While reading an earlier page, have the other client send three messages. The same passage stays visible and the new-message count increases by three. Select the control and verify all three appear once, in order. With the latest view open and a draft in progress, briefly disconnect the browser while the other client sends two more messages. On reconnection both appear once and the draft is intact.
5. **Enforce sign-in.** Sign out while another tab has the conversation open. A new channel message must stay private, and an attempted submission from the old tab must send nothing to IRC. Sign back in and verify the new channel message is in history.
