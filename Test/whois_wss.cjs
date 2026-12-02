const {openMemberActions} = require('./member_actions.cjs');
const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, holdSocketFrame, holdSocketRequest} = require('./hold_socket.cjs');
const input = readline.createInterface({input: process.stdin})[Symbol.asyncIterator]();
async function fixture(command, ...args) {
  process.stdout.write(JSON.stringify([command, ...args]) + '\n');
  const line = await input.next(); assert.ok(!line.done); return JSON.parse(line.value);
}
(async () => {
  const browser = await chromium.launch({channel: process.argv[2] || 'chrome', headless: true});
  try {
    const context = await browser.newContext({ignoreHTTPSErrors: true});
    const [name, ...rest] = process.env.SUDA_TEST_COOKIE.split('=');
    await context.addCookies([{name, value: rest.join('='), domain: 'localhost', path: '/', secure: true, httpOnly: true}]);
    const first = await context.newPage(), second = await context.newPage();
    for (const page of [first, second]) {
      await watchSocket(page);
      await page.goto('https://localhost:44444/history?conversation=' + process.env.SUDA_TEST_CHANNEL);
      await page.waitForFunction(() => window.SudaRoster?.current);
      await expect(page.locator('.member-whois')).toHaveCount(3);
      await expect(page.locator('#members-status')).toHaveClass('visually-hidden');
      await expect(page.locator('.member-whois').first()).toBeHidden();
      await expect(page.locator('.member-menu details')).toHaveCount(0);
    }
    assert.equal(await fixture('count'), 0);
    const action = (page, nick) => page.locator('.member-row').filter({has: page.locator('.member-nickname', {hasText: new RegExp('^' + nick + '$')})}).getByRole('menuitem', {name: 'Look up ' + nick, exact: true, includeHidden: true});
    const provisional = await holdSocketFrame(first, 'members.open');
    await openMemberActions(first, 'Peer');
    await action(first, 'Peer').click();
    await openMemberActions(first, 'Peer');
    await action(first, 'Peer').click(); // Repeated action never queues WHOIS.
    await expect.poll(() => fixture('count')).toBe(1);
    await fixture('irc', ':Visitor!u@h JOIN #send');
    await provisional.ready();
    assert.equal(await first.evaluate(() => window.SudaRoster.current), false);
    await fixture('reply', 0);
    await first.waitForFunction(() => window.socketProbe.latest['members.whois']?.type === 'result');
    await expect(first.locator('#whois-details')).toBeEmpty();
    await provisional.release();
    await expect(first.locator('#whois-details')).toContainText('lookup-private-account');
    await fixture('irc', ':local MODE #send +o Peer', ':Another!u@h JOIN #send');
    await first.waitForFunction(() => window.SudaRoster?.current && window.SudaRoster.snapshot.members.some(member => member.nickname === 'Another'));
    await expect(first.locator('#whois-details')).toContainText('lookup-private-account');
    await expect(second.locator('#member-whois')).toBeHidden();
    assert.equal(await fixture('count'), 1);
    const storage = await first.evaluate(async () => {
      const values = [JSON.stringify(localStorage), JSON.stringify(sessionStorage)];
      for (const entry of await indexedDB.databases()) {
        const db = await new Promise((resolve, reject) => { const req = indexedDB.open(entry.name); req.onsuccess = () => resolve(req.result); req.onerror = () => reject(req.error); });
        for (const name of db.objectStoreNames) {
          values.push(await new Promise((resolve, reject) => { const req = db.transaction(name).objectStore(name).getAll(); req.onsuccess = () => resolve(JSON.stringify(req.result)); req.onerror = () => reject(req.error); }));
        }
        db.close();
      }
      return values.join('\n');
    });
    assert.ok(!storage.includes('lookup-private-'));
    await first.waitForTimeout(1100);
    const oldToken = await first.evaluate(() => window.SudaRoster.snapshot.members.find(member => member.nickname === 'Peer').member);
    const held = await holdSocketFrame(first, 'members.whois');
    await openMemberActions(first, 'Peer');
    await action(first, 'Peer').click();
    await expect.poll(() => fixture('count')).toBe(2);
    await fixture('reply', 1); await held.ready();
    await fixture('irc', ':Peer!u@h NICK Renamed', ':Renamed!u@h PART #send', ':Peer!u@h JOIN #send');
    await first.waitForFunction(token => window.SudaRoster?.current && window.SudaRoster.snapshot.members.find(member => member.nickname === 'Peer')?.member !== token, oldToken);
    await held.release();
    await expect(first.locator('#member-whois')).toBeHidden();
    await expect(first.locator('#whois-details')).toBeEmpty();
    // Delay an actual outgoing request until its token has been retired.
    await first.waitForTimeout(1100);
    const request = await holdSocketRequest(first, 'members.whois');
    await openMemberActions(first, 'Peer');
    await action(first, 'Peer').click(); await request.ready();
    await fixture('irc', ':Peer!u@h PART #send', ':Peer!u@h JOIN #send');
    await request.release();
    await first.waitForTimeout(100);
    assert.equal(await fixture('count'), 2);
    // A retained roster stays inspectable, but disabled actions cannot replace the current explicit selection.
    await first.waitForTimeout(1100);
    const churn = await holdSocketFrame(first, 'members.open');
    await openMemberActions(first, 'Peer');
    await action(first, 'Peer').click();
    await expect.poll(() => fixture('count')).toBe(3);
    const retainedId = await first.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'members.whois').at(-1).id);
    await fixture('irc', ':Churn!u@h JOIN #send');
    await churn.ready();
    assert.equal(await first.evaluate(() => window.SudaRoster.current), false);
    await expect(first.locator('#workspace-roster')).toBeVisible();
    await expect(action(first, 'Other')).toBeDisabled();
    await expect(action(first, 'Peer')).toBeDisabled();
    await action(first, 'Other').evaluate(button => button.click()); // A disabled native action is not a new selection.
    assert.equal(await first.evaluate(() => window.SudaRoster.current), false);
    assert.equal(await fixture('count'), 3);
    await fixture('reply', 2);
    await first.waitForFunction(id => window.socketProbe.latest['members.whois']?.id === id, retainedId);
    await expect(first.locator('#whois-details')).toBeEmpty(); // Still deferred while the retained snapshot is provisional.
    await churn.release();
    await first.waitForFunction(() => window.SudaRoster?.current);
    await expect(first.locator('#whois-status')).toHaveText('IRC details for Peer');
    await expect(first.locator('#whois-details')).toContainText('lookup-private-account');
    await expect(action(first, 'Other')).toBeEnabled();
    assert.equal(await fixture('count'), 3);
    // Reconnect clears private results and never retries a lookup.
    const connections = await first.evaluate(() => window.socketProbe.connections.length);
    await first.evaluate(() => window.socketProbe.connections.at(-1).close());
    await first.waitForFunction(count => window.socketProbe.connections.length > count && window.SudaRoster?.current, connections);
    assert.equal(await fixture('count'), 3);
    await expect(first.locator('#whois-details')).toBeEmpty();
    await context.close();
  } finally { await browser.close(); }
})().then(() => { process.stdin.destroy(); }).catch(error => { console.error(error); process.exitCode = 1; process.stdin.destroy(); });
