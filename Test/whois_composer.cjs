const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, holdSocketFrame, holdSocketRequest} = require('./hold_socket.cjs');
const {openMemberActions} = require('./member_actions.cjs');

const expect = baseExpect.configure({timeout: 15000});
const input = readline.createInterface({input: process.stdin})[Symbol.asyncIterator]();
const historyUrl = 'https://localhost:44444/history?conversation=' + process.env.SUDA_TEST_CHANNEL;
const lookup = '/WHOIS {pEeR}';

async function fixture(command, ...args) {
  process.stdout.write(JSON.stringify([command, ...args]) + '\n');
  const line = await input.next();
  assert.ok(!line.done);
  return JSON.parse(line.value);
}

async function submit(page, text, button = false) {
  const draft = page.locator('#draft'), send = page.locator('#send');
  await draft.fill(text);
  await expect(send).toBeEnabled();
  if (button) await send.click();
  else await draft.press('Enter');
}

async function ready(page) {
  await page.waitForFunction(() => window.SudaRoster?.current && window.SudaChannelControls.binding);
}

async function whoisRequests(page) {
  return page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'members.whois'));
}

async function savedPending(page) {
  return page.locator('#composer').evaluate(form => {
    const key = 'SudaGureumDraft:0.9:' + JSON.stringify(
      [form.dataset.account, form.dataset.server, form.dataset.kind, form.elements.conversation.value]);
    return JSON.parse(sessionStorage.getItem(key)).pending;
  });
}

async function visibleInChat(page) {
  const panel = page.locator('.workspace-chat #member-whois');
  await expect(panel).toBeVisible();
  await expect(panel.getByRole('button', {name: 'Close member details'})).toBeFocused();
  await expect(page.locator('#workspace-roster')).toBeHidden();
  assert.equal(await panel.evaluate(node => {
    const rect = node.getBoundingClientRect(), view = window.visualViewport;
    return rect.top >= view.offsetTop && rect.left >= view.offsetLeft &&
      rect.bottom <= view.offsetTop + view.height && rect.right <= view.offsetLeft + view.width;
  }), true, 'WHOIS panel should fit in the visible chat viewport');
  return panel;
}

async function composerCase(context) {
  const desktop = await context.newPage(), mobile = await context.newPage();
  const errors = [];
  await desktop.setViewportSize({width: 1100, height: 700});
  await mobile.setViewportSize({width: 390, height: 650});
  for (const page of [desktop, mobile]) {
    page.on('pageerror', error => errors.push(error.message));
    await watchSocket(page);
    await page.goto(historyUrl);
    await ready(page);
    await page.waitForFunction(() => window.SudaRoster.snapshot?.case_mapping === 'rfc1459' &&
      window.SudaRoster.snapshot.members.some(member => member.nickname === '[Peer]'));
  }

  const details = desktop.locator('#workspace-details > summary');
  await details.click();
  await desktop.getByRole('button', {name: 'Composer commands'}).click();
  const commandHelp = desktop.getByRole('dialog', {name: 'Composer commands'});
  const whoisHelp = commandHelp.locator('[data-command="whois"]');
  await expect(whoisHelp.getByRole('heading', {name: '/whois Nick'})).toBeVisible();
  await expect(whoisHelp).toContainText('an unambiguous nickname in its current roster');
  await commandHelp.getByRole('button', {name: 'Close help'}).click();
  await details.click();

  const roster = desktop.locator('#workspace-roster');
  const members = desktop.locator('#workspace-members-toggle');
  const draft = desktop.locator('#draft'), feedback = desktop.locator('#send-status');
  const detail = desktop.locator('#whois-details');
  for (const [text, message] of [
    ['/whois', /one valid nickname/],
    ['/whois [Peer] extra', /one valid nickname/],
    ['/whois Peer,Other', /one valid nickname/],
    ['/whois Missing', /not in the current channel roster/],
    ['/whois [Pe', /not in the current channel roster/]
  ]) {
    await submit(desktop, text, true);
    await expect(feedback).toContainText(message);
    await expect(draft).toHaveValue(text);
  }
  const heldRoster = await holdSocketFrame(desktop, 'members.open');
  await fixture('irc', ':Visitor!u@h JOIN #send');
  await heldRoster.ready();
  await submit(desktop, lookup);
  await expect(feedback).toContainText('Channel members are updating.');
  assert.equal((await whoisRequests(desktop)).length, 0);
  await heldRoster.release();
  await ready(desktop);

  // The IRC service retires a collided roster and requests a fresh NAMES.
  await fixture('irc', ':local 005 Collector CASEMAPPING=ascii :supported', ':{Peer}!u@h JOIN #send');
  await desktop.waitForFunction(() => window.SudaRoster?.current &&
    window.SudaRoster.snapshot.members.some(member => member.nickname === '{Peer}'));
  await fixture('irc', ':local 005 Collector CASEMAPPING=rfc1459 :supported');
  await desktop.waitForFunction(() => window.SudaRoster?.snapshot?.state === 'loading');
  await submit(desktop, lookup, true);
  await expect(feedback).toContainText('Channel members are loading.');
  assert.equal((await whoisRequests(desktop)).length, 0);
  assert.equal(await fixture('count'), 0);
  await fixture('names', '[Peer]', 'Other');
  await ready(desktop);
  await ready(mobile);

  if (!await roster.isVisible()) await members.click();
  await openMemberActions(desktop, '[Peer]');
  await roster.getByRole('menuitem', {name: 'Look up [Peer]', exact: true}).click();
  await expect.poll(() => fixture('count')).toBe(1);
  await fixture('reply', 0);
  await expect(detail).toContainText('lookup-private-account');
  const accessibleDetails = await detail.locator('dt, dd').allTextContents();
  const [firstAction] = await whoisRequests(desktop);
  await members.click();
  await expect(roster).toBeHidden();

  const expected = await desktop.evaluate(() => {
    const {server, channel, generation, membership, members} = window.SudaRoster.snapshot;
    return {server, channel, generation, membership, member: members.find(member => member.nickname === '[Peer]').member};
  });
  assert.deepEqual(firstAction.params, expected);
  await desktop.waitForTimeout(1100); // Both browser views share the IRC lookup rate limit.
  await submit(desktop, lookup, true);
  const desktopPanel = await visibleInChat(desktop);
  await expect.poll(() => fixture('count')).toBe(2);
  assert.deepEqual((await whoisRequests(desktop)).at(-1).params, expected);
  assert.equal(await fixture('target', 1), '[Peer]');
  await fixture('reply', 1);
  await expect(detail.locator('dt, dd')).toHaveText(accessibleDetails);
  await expect(desktop.locator('#history-log')).not.toContainText('lookup-private-');
  assert.equal(await desktop.evaluate(() => [sessionStorage, localStorage]
    .some(storage => JSON.stringify(storage).includes('lookup-private-'))), false);
  await expect(mobile.locator('#member-whois')).toBeHidden();
  await expect(draft).toHaveValue('');
  await desktopPanel.getByRole('button', {name: 'Close member details'}).press('Escape');
  await expect(draft).toBeFocused();
  await expect(desktopPanel).toBeHidden();

  await mobile.waitForTimeout(1100);
  // A pending chat submission retains its ID and recovery text during the mobile lookup.
  const chat = await holdSocketRequest(mobile, 'submission.send');
  await submit(mobile, 'chat pending during WHOIS');
  const chatRequest = await chat.ready();
  const pending = await savedPending(mobile);
  assert.equal(pending.id, chatRequest.params.id);
  assert.equal(pending.text, 'chat pending during WHOIS');
  await submit(mobile, lookup);
  const mobilePanel = await visibleInChat(mobile);
  await expect.poll(() => fixture('count')).toBe(3);
  const mobileDraft = mobile.locator('#draft');
  await mobileDraft.fill('newer mobile edit');
  await fixture('reply', 2);
  await expect(mobilePanel.locator('dt, dd')).toHaveText(accessibleDetails);
  await expect(mobileDraft).toHaveValue('newer mobile edit');
  assert.deepEqual(await savedPending(mobile), pending);
  await mobilePanel.getByRole('button', {name: 'Close member details'}).click();
  await expect(mobileDraft).toBeFocused();
  await expect(mobilePanel).toBeHidden();
  await chat.release();
  await expect.poll(() => savedPending(mobile)).toBeNull();
  await expect(mobileDraft).toHaveValue('newer mobile edit');

  await desktop.waitForTimeout(1100);
  // Hold a real correlated private reply across rename, departure and reuse of the nick.
  const heldReply = await holdSocketFrame(desktop, 'members.whois');
  await submit(desktop, lookup);
  await visibleInChat(desktop);
  await expect.poll(() => fixture('count')).toBe(4);
  await fixture('reply', 3);
  await heldReply.ready();
  await fixture('irc', ':[Peer]!u@h NICK Renamed', ':Renamed!u@h PART #send', ':[Peer]!new@h JOIN #send');
  await desktop.waitForFunction(token => window.SudaRoster?.current &&
    window.SudaRoster.snapshot.members.some(member => member.nickname === '[Peer]' && member.member !== token), expected.member);
  await heldReply.release();
  await expect(desktopPanel).toBeHidden();
  await expect(detail).toBeEmpty();
  await expect(feedback).toContainText('This member is no longer current.');
  await expect(draft).toHaveValue(lookup);
  await expect(draft).toBeFocused();

  // A server-side nickname error uses the same panel and retains the draft for retry.
  await desktop.waitForTimeout(1100);
  await submit(desktop, lookup);
  await expect.poll(() => fixture('count')).toBe(5);
  await fixture('reply', 4, 'unknown');
  await expect(desktopPanel.locator('#whois-status')).toHaveText('This nickname was not found.');
  await expect(draft).toHaveValue(lookup);
  await desktopPanel.getByRole('button', {name: 'Close member details'}).click();

  await mobile.evaluate(() => {
    window.socketProbe.outage = true;
    window.socketProbe.connections.at(-1).close();
  });
  await mobile.waitForFunction(() => !window.SudaChannelControls.binding && !window.SudaRoster.current);
  await submit(mobile, lookup, true);
  await expect(mobile.locator('#send-status')).toContainText('Wait for the live connection');
  await expect(mobile.locator('#member-whois')).toBeHidden();
  assert.equal((await whoisRequests(mobile)).length, 1);

  await submit(desktop, '/query Other');
  await expect(desktop.locator('#composer')).toHaveAttribute('data-kind', 'peer');
  await submit(desktop, '/help whois');
  await expect(whoisHelp).toContainText('Channel conversations only.');
  await commandHelp.getByRole('button', {name: 'Close help'}).click();
  await submit(desktop, '/whois [Peer]');
  await expect(feedback).toContainText('Use /whois in a channel');
  assert.equal((await whoisRequests(desktop)).length, 0);
  assert.equal(await fixture('count'), 5);
  assert.deepEqual(errors, []);
}

(async () => {
  const browser = await chromium.launch({channel: process.argv[2] || 'chrome', headless: true});
  try {
    const context = await browser.newContext({ignoreHTTPSErrors: true});
    const [name, ...rest] = process.env.SUDA_TEST_COOKIE.split('=');
    await context.addCookies([{name, value: rest.join('='), domain: 'localhost', path: '/', secure: true, httpOnly: true}]);
    await composerCase(context);
  } finally { await browser.close(); }
})().then(() => { process.stdin.destroy(); }).catch(error => { console.error(error); process.exitCode = 1; process.stdin.destroy(); });
