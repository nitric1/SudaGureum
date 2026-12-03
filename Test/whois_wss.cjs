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
      await expect(page.locator('#members-list .member-menu details')).toHaveCount(0);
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
    // The archived sender uses the current case-mapped token for this channel.
    await first.bringToFront();
    await first.setViewportSize({width: 390, height: 650});
    const roster = first.locator('#workspace-roster'), history = first.locator('#history-log');
    await expect(roster).toBeHidden();
    await fixture('irc', ':pEeR!u@h PRIVMSG #send :nickname menu history');
    const nick = history.getByRole('button', {name: 'Actions for pEeR in history', exact: true});
    await expect(nick).toBeVisible();
    await nick.scrollIntoViewIfNeeded();
    const scroll = () => history.evaluate(log => log.scrollTop);
    const before = await scroll(), url = first.url();
    await nick.hover();
    await expect(nick).toHaveCSS('text-decoration-line', 'underline');
    await nick.click();
    const historyMenu = history.getByRole('menu', {name: 'Actions for Peer', exact: true});
    const historyLookup = historyMenu.getByRole('menuitem', {name: 'Look up Peer', exact: true});
    await expect(historyLookup).toBeFocused();
    await expect(historyMenu).toContainText('Current member: Peer');
    await expect(historyMenu.getByRole('menuitem', {name: 'Kick', exact: true})).toBeVisible();
    await historyLookup.press('Escape');
    await expect(nick).toBeFocused();
    await expect(historyMenu).toBeHidden();
    assert.equal(await scroll(), before);
    assert.equal(first.url(), url);
    await nick.press('Space');
    const token = await first.evaluate(() => window.SudaRoster.snapshot.members.find(member => member.nickname === 'Peer').member);
    await historyLookup.press('Enter');
    const chatDetails = first.locator('.workspace-chat #member-whois');
    const closeDetails = chatDetails.getByRole('button', {name: 'Close member details'});
    await expect(chatDetails).toBeVisible();
    await expect(closeDetails).toBeFocused();
    await expect(roster).toBeHidden();
    await expect.poll(() => fixture('count')).toBe(4);
    const requestParams = await first.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'members.whois').at(-1).params);
    assert.equal(requestParams.member, token);
    assert.equal(requestParams.server, await first.locator('#composer').getAttribute('data-server'));
    assert.equal(requestParams.channel, process.env.SUDA_TEST_CHANNEL);
    await fixture('reply', 3);
    await expect(chatDetails.locator('dl')).toContainText('lookup-private-account');
    await expect(closeDetails).toBeFocused();
    await closeDetails.press('Escape');
    await expect(nick).toBeFocused();
    await expect(chatDetails).toBeHidden();
    assert.equal(await scroll(), before);

    await first.waitForTimeout(1100);
    await nick.press('Enter');
    await historyLookup.press('Enter');
    await expect(closeDetails).toBeFocused();
    await expect.poll(() => fixture('count')).toBe(5);
    await closeDetails.press('Escape');
    await expect(nick).toBeFocused();
    const draft = first.locator('#draft');
    await draft.focus();
    await fixture('reply', 4);
    await first.waitForFunction(() => window.socketProbe.latest['members.whois']?.id ===
      window.socketProbe.requests.filter(r => r.op === 'members.whois').at(-1).id);
    await expect(chatDetails).toBeHidden();
    await expect(chatDetails.locator('dl')).toBeEmpty();
    await expect(draft).toBeFocused();

    await nick.click();
    await fixture('irc', ':Peer!u@h PART #send', ':Peer!other@h JOIN #send');
    await expect(historyMenu).toBeHidden();
    await expect(nick).toBeFocused();
    await first.waitForFunction(old => window.SudaRoster.current &&
      window.SudaRoster.snapshot.members.some(m => m.nickname === 'Peer' && m.member !== old), token);
    assert.equal(await fixture('count'), 5);

    await fixture('irc', ':Peer!other@h PART #send');
    await first.waitForFunction(() => window.SudaRoster.current &&
      !window.SudaRoster.snapshot.members.some(m => m.nickname === 'Peer'));
    await nick.click();
    await expect(history.getByRole('menuitem', {name: 'Message pEeR', exact: true})).toBeEnabled();
    await expect(history.getByRole('menuitem')).toHaveCount(1);
    await Promise.all([
      first.waitForURL(target => target.searchParams.get('conversation') !== process.env.SUDA_TEST_CHANNEL),
      history.getByRole('menuitem', {name: 'Message pEeR', exact: true}).click()
    ]);
    const destination = first.locator('#composer');
    await expect(destination).toHaveAttribute('data-kind', 'peer');
    const address = await destination.getAttribute('data-target');
    const server = await destination.getAttribute('data-server');
    assert.equal(server, requestParams.server);
    assert.equal(address.toLowerCase(), 'peer');
    await fixture('irc', ':' + address + '!u@h PRIVMSG Collector :nickname menu private');
    const dm = history.getByRole('button', {name: 'Actions for ' + address + ' in history', exact: true});
    await dm.click();
    await expect(history.getByRole('menuitem')).toHaveCount(1);
    await history.getByRole('menuitem', {name: 'Reply to ' + address, exact: true}).click();
    await expect(first.locator('#draft')).toBeFocused();
    assert.equal(await fixture('count'), 5);
    await context.close();
  } finally { await browser.close(); }
})().then(() => { process.stdin.destroy(); }).catch(error => { console.error(error); process.exitCode = 1; process.stdin.destroy(); });
