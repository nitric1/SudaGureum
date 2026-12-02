'use strict';
const {openDetails} = require('./history_view.cjs');
// Reusable Playwright channel control flows; importing does not launch a browser.
// Reuse the existing Python <-> Node fixture bridge; required additions:
// checkpoint -> action-frame count; expect-control(exact) -> held record index;
// confirm-control(index), refuse-control(index,numeric), assert-no-actions(count);
// irc(...lines), fence(). All control replies remain explicitly held.
// Action frames include TOPIC queries, MODE, INVITE, KICK, PRIVMSG, WHOIS, NICK and AWAY.

function row(page, nickname) {
  return page.locator('.member-row').filter({has: page.getByText(nickname, {exact: true})});
}
async function menu(page, nickname) {
  const button = row(page, nickname).getByRole('button', {name: 'Actions for ' + nickname, exact: true});
  await button.focus();
  await button.press('Enter');
}
async function submit(page, text) {
  await page.locator('#draft').fill(text);
  await page.locator('#draft').press('Enter');
}
async function release(fixture, frame) {
  const index = await fixture('expect-control', frame);
  await fixture('confirm-control', index);
}

async function topicUI({first, second, fixture, expect}) {
  await openDetails(first);
  await openDetails(second);
  const text = first.locator('#topic-text'), other = second.locator('#topic-text');
  const original = await text.textContent();
  const checkpoint = await fixture('checkpoint');
  await first.getByRole('button', {name: 'Edit topic', exact: true}).click();
  const editor = first.getByLabel('Topic text', {exact: true});
  await expect(editor).toHaveValue(original === 'No topic is set.' ? '' : original);
  await editor.fill('cancelled edit');
  await first.getByRole('button', {name: 'Cancel topic edit', exact: true}).click();
  await fixture('assert-no-actions', checkpoint);
  await expect(text).toHaveText(original);

  await first.getByRole('button', {name: 'Edit topic', exact: true}).click();
  await editor.fill('two  spaces <b>& 구름');
  await first.getByRole('button', {name: 'Save topic', exact: true}).click();
  const held = await fixture('expect-control', 'TOPIC #send :two  spaces <b>& 구름');
  await expect(text).toHaveText(original);
  await expect(other).toHaveText(original);
  await fixture('confirm-control', held);
  await expect(text).toHaveText('two  spaces <b>& 구름');
  await expect(other).toHaveText('two  spaces <b>& 구름');
  await expect(text.locator('b')).toHaveCount(0);

  await first.getByRole('button', {name: 'Edit topic', exact: true}).click();
  await first.getByRole('button', {name: 'Clear topic', exact: true}).click();
  await release(fixture, 'TOPIC #send :');
  await expect(text).toHaveText('No topic is set.');
  await expect(other).toHaveText('No topic is set.');

  await first.getByRole('button', {name: 'Edit topic', exact: true}).click();
  await editor.fill('refused text');
  await first.getByRole('button', {name: 'Save topic', exact: true}).click();
  const denied = await fixture('expect-control', 'TOPIC #send :refused text');
  await fixture('refuse-control', denied, '482');
  await expect(text).toHaveText('No topic is set.');
  await expect(editor).toHaveValue('refused text');
}

async function roleUI({first, fixture, expect}) {
  const compact = row(first, 'Peer');
  await expect(compact.locator('summary')).toHaveCount(1);
  await expect(compact.locator('details details')).toHaveCount(0);
  await expect(compact.locator('.member-whois')).toBeHidden();
  await expect(compact.locator('.member-message')).toBeHidden();
  await expect(first.locator('#members-status')).toHaveClass('visually-hidden');
  const sizes = await compact.evaluate(node => ({row: node.getBoundingClientRect().height, trigger: node.querySelector('summary').getBoundingClientRect().height}));
  require('node:assert/strict').ok(sizes.row <= sizes.trigger + 8, 'Ordinary member must occupy one compact row');
  await first.bringToFront();
  await menu(first, 'Peer');
  const reads = await first.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'conversation.read').length);
  await fixture('messages', 'incoming while member actions cover history');
  await expect(first.locator('#new-messages')).toHaveText('New messages (1)');
  await expect(first.locator('#history-messages tbody pre').filter({hasText: 'incoming while member actions cover history'})).toBeVisible();
  require('node:assert/strict').equal(await first.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'conversation.read').length), reads, 'Covered log advanced reading');
  await row(first, 'Peer').getByRole('button', {name: 'Actions for Peer', exact: true}).press('Escape');
  // Dismissing the menu exposes this final row and permits the normal read preflight.
  const displayed = await first.locator('#history-messages tbody tr').last().getAttribute('data-archive-id');
  await expect.poll(() => first.evaluate(id => window.socketProbe.requests.some(request => request.op === 'conversation.read' && request.params.displayed === id), displayed)).toBe(true);
  const checkpoint = await fixture('checkpoint');
  const opener = row(first, 'Peer').getByRole('button', {name: 'Actions for Peer', exact: true});
  await opener.focus(); await opener.press('ArrowUp');
  const last = first.locator('.member-menu[open] [role=menuitem]:enabled').last();
  await expect(last).toBeFocused(); await last.press('Escape');
  await expect(opener).toBeFocused(); await fixture('assert-no-actions', checkpoint);
  // Seed @+Peer. All four actions must be available independently of highest role.
  for (const [label, mode, prefix] of [
    ['Revoke operator', '-o', '+'], ['Grant operator', '+o', '@'],
    ['Revoke voice', '-v', '@'], ['Revoke operator', '-o', ''],
    ['Grant voice', '+v', '+']
  ]) {
    const beforeRevision = await first.evaluate(() => window.SudaRoster.snapshot.revision);
    await menu(first, 'Peer');
    const item = first.getByRole('menuitem', {name: label, exact: true});
    await item.focus(); await item.press('Enter');
    await release(fixture, 'MODE #send ' + mode + ' Peer');
    await expect(first.locator('#channel-control-status')).toHaveText('IRC confirmed ' + mode + ' for Peer.');
    await expect(first.locator('#channel-control-status')).toBeVisible();
    await expect(first.locator('#workspace-details')).not.toHaveAttribute('open', '');
    await first.waitForFunction(previous => window.SudaRoster.current && window.SudaRoster.snapshot.revision !== previous, beforeRevision);
    await expect(row(first, 'Peer').locator('.member-prefix')).toHaveText(prefix);
    await expect(row(first, 'Peer').locator('.member-nickname')).toHaveText('Peer');
  }
  for (const mode of ['+o', '-v', '+v', '-o']) {
    const revision = await first.evaluate(() => window.SudaRoster.snapshot.revision);
    await submit(first, '/mode ' + mode + ' Peer');
    const held = await fixture('expect-control', 'MODE #send ' + mode + ' Peer');
    await first.locator('#draft').fill('newer role draft');
    await fixture('confirm-control', held);
    await expect(first.locator('#draft')).toHaveValue('newer role draft');
    await expect(first.locator('#send-status')).toHaveText('IRC confirmed the channel command.');
    await first.waitForFunction(previous => window.SudaRoster.current && window.SudaRoster.snapshot.revision !== previous, revision);
  }
  const beforeNoop = await fixture('checkpoint');
  await submit(first, '/mode +v Peer');
  await expect(first.locator('#send-status')).toHaveText('The member already has that role state.');
  await expect(first.locator('#draft')).toHaveValue('');
  await fixture('assert-no-actions', beforeNoop);
}

async function inviteUI({first, fixture, expect}) {
  await openDetails(first);
  const count = await first.locator('.member-row').count();
  await first.getByLabel('Invite nickname', {exact: true}).fill('Visitor');
  await first.getByRole('button', {name: 'Invite', exact: true}).click();
  await release(fixture, 'INVITE Visitor #send');
  await expect(first.getByLabel('Invite nickname', {exact: true})).toHaveValue('');
  await expect(first.locator('.member-row')).toHaveCount(count);
  await expect(row(first, 'Visitor')).toHaveCount(0);

  await first.getByLabel('Invite nickname', {exact: true}).fill('Denied');
  await first.getByRole('button', {name: 'Invite', exact: true}).click();
  const denied = await fixture('expect-control', 'INVITE Denied #send');
  await fixture('refuse-control', denied, '482');
  await expect(first.locator('#channel-control-status')).toHaveText('IRC refused the invite. Your nickname remains editable.');
  await expect(first.getByLabel('Invite nickname', {exact: true})).toHaveValue('Denied');
  await expect(first.locator('.member-row')).toHaveCount(count);
  await first.locator('#draft').fill('/invite   TypedVisitor');
  await first.locator('#draft').press('Enter');
  const typed = await fixture('expect-control', 'INVITE TypedVisitor #send');
  await first.locator('#draft').fill('newer invite draft');
  await fixture('confirm-control', typed);
  await expect(first.locator('#send-status')).toHaveText('IRC confirmed the channel command.');
  await expect(first.locator('#draft')).toHaveValue('newer invite draft');
}

async function kickUI({first, fixture, expect}) {
  const checkpoint = await fixture('checkpoint');
  await menu(first, 'Peer');
  await first.getByRole('menuitem', {name: 'Kick', exact: true}).click();
  const confirmation = first.getByRole('dialog', {name: 'Confirm kick', exact: true});
  await expect(confirmation).toBeVisible();
  await expect(first.locator('#workspace-details')).not.toHaveAttribute('open', '');
  await expect(confirmation.getByLabel('Reason (optional)', {exact: true})).toBeFocused();
  await confirmation.getByLabel('Reason (optional)', {exact: true}).fill('invalid\x01reason');
  await confirmation.getByRole('button', {name: 'Kick Peer', exact: true}).click();
  await expect(first.locator('#kick-feedback')).toBeVisible();
  await expect(first.locator('#kick-feedback')).toHaveText('Enter one reason without protocol or CTCP delimiters.');
  await fixture('assert-no-actions', checkpoint);
  await expect(confirmation).toContainText('#send');
  await expect(confirmation).toContainText('Peer');
  await confirmation.getByRole('button', {name: 'Cancel', exact: true}).click();
  await expect(row(first, 'Peer').getByRole('button', {name: 'Actions for Peer', exact: true})).toBeFocused();
  await fixture('assert-no-actions', checkpoint);
  await expect(row(first, 'Peer')).toHaveCount(1);

  await menu(first, 'Peer');
  await first.getByRole('menuitem', {name: 'Kick', exact: true}).click();
  await confirmation.getByLabel('Reason (optional)', {exact: true}).fill('retained refusal');
  await confirmation.getByRole('button', {name: 'Kick Peer', exact: true}).click();
  const denied = await fixture('expect-control', 'KICK #send Peer :retained refusal');
  await fixture('refuse-control', denied, '482');
  await expect(first.locator('#channel-control-status')).toHaveText('IRC refused the kick. The reason is retained for this member.');
  await expect(first.locator('#channel-control-status')).toBeVisible();
  await expect(row(first, 'Peer')).toHaveCount(1);
  await menu(first, 'Peer');
  await first.getByRole('menuitem', {name: 'Kick', exact: true}).click();
  await expect(confirmation.getByLabel('Reason (optional)', {exact: true})).toHaveValue('retained refusal');
  await confirmation.getByLabel('Reason (optional)', {exact: true}).fill('two  spaces 구름');
  await confirmation.getByRole('button', {name: 'Kick Peer', exact: true}).click();
  const held = await fixture('expect-control', 'KICK #send Peer :two  spaces 구름');
  await expect(row(first, 'Peer')).toHaveCount(1);
  await fixture('confirm-control', held);
  await expect(row(first, 'Peer')).toHaveCount(0);
}

async function composerChannels({first, fixture, expect}) {
  for (const [input, wire] of [
    ['/topic from  composer', 'TOPIC #send :from  composer'],
    ['/mode -o Peer', 'MODE #send -o Peer'], ['/mode -v Peer', 'MODE #send -v Peer'],
    ['/mode +o Peer', 'MODE #send +o Peer'], ['/mode +v Peer', 'MODE #send +v Peer'],
    ['/invite Visitor', 'INVITE Visitor #send']
  ]) {
    const revision = await first.evaluate(() => window.SudaRoster.snapshot.revision);
    await submit(first, input);
    const held = await fixture('expect-control', wire);
    await first.locator('#draft').fill('newer edit');
    await fixture('confirm-control', held);
    await expect(first.locator('#send-status')).toHaveText('IRC confirmed the channel command.');
    await expect(first.locator('#draft')).toHaveValue('newer edit');
    if (input.startsWith('/mode '))
      await first.waitForFunction(previous => window.SudaRoster.current && window.SudaRoster.snapshot.revision !== previous, revision);
  }
  const checkpoint = await fixture('checkpoint');
  await submit(first, '/topic'); // Known local topic only; must emit no IRC query.
  await fixture('assert-no-actions', checkpoint);
  for (const input of ['/mode +ov Peer', '/mode +o Peer Other', '/mode #other +o Peer',
                       '/invite A,B', '/invite A B', '/kick', '/kick Missing']) {
    await submit(first, input);
    await fixture('fence');
    await fixture('assert-no-actions', checkpoint);
    await expect(first.locator('#draft')).toHaveValue(input);
  }
  await submit(first, '/kick Peer');
  const confirmation = first.getByRole('dialog', {name: 'Confirm kick', exact: true});
  await expect(confirmation).toBeVisible();
  await fixture('assert-no-actions', checkpoint);
  await confirmation.getByRole('button', {name: 'Cancel', exact: true}).click();
  await fixture('assert-no-actions', checkpoint);
  await expect(first.locator('#draft')).toHaveValue('/kick Peer');
  await submit(first, '/kick Peer');
  await expect(confirmation).toBeVisible();
  await confirmation.getByRole('button', {name: 'Kick Peer', exact: true}).click();
  await release(fixture, 'KICK #send Peer');
  await expect(row(first, 'Peer')).toHaveCount(0);
}

async function staleConfirmation({first, fixture, expect}) {
  const checkpoint = await fixture('checkpoint');
  await menu(first, 'Peer');
  await first.getByRole('menuitem', {name: 'Kick', exact: true}).click();
  const confirmation = first.getByRole('dialog', {name: 'Confirm kick', exact: true});
  await expect(confirmation).toBeVisible();
  await confirmation.getByLabel('Reason (optional)', {exact: true}).fill('never transfer this reason');
  const oldMember = await row(first, 'Peer').getAttribute('data-member');
  await fixture('irc', ':Peer!old@host NICK Renamed', ':Peer!replacement@host JOIN #send');
  await expect(confirmation).toBeHidden();
  await fixture('assert-no-actions', checkpoint);
  await first.waitForFunction(old => window.SudaRoster.current && window.SudaRoster.snapshot.members.some(member => member.nickname === 'Peer' && member.member !== old), oldMember);
  await menu(first, 'Peer');
  await first.getByRole('menuitem', {name: 'Kick', exact: true}).click();
  await expect(confirmation.getByLabel('Reason (optional)', {exact: true})).toHaveValue('');
  await fixture('irc', ':Collector!u@h PART #send', ':Collector!u@h JOIN #send');
  await expect(confirmation).toBeHidden();
  await fixture('assert-no-actions', checkpoint);
}

module.exports = {topicUI, roleUI, inviteUI, kickUI, composerChannels, staleConfirmation};

