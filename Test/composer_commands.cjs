'use strict';
const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {watchSocket, holdSocketFrame} = require('./hold_socket.cjs');
const {expect: baseExpect} = require('playwright/test');
const expect = baseExpect.configure({timeout: 15000});
const lines = readline.createInterface({input: process.stdin});
const input = lines[Symbol.asyncIterator]();
const fixture = async (command, ...args) => {
  process.stdout.write(JSON.stringify([command, ...args]) + '\n');
  const next = await input.next(); assert.ok(!next.done); return JSON.parse(next.value);
};
(async () => {
  const browser = await chromium.launch({channel: process.argv[2] || 'chrome'});
  try {
    const page = await browser.newPage({ignoreHTTPSErrors: true});
    const errors = []; page.on('pageerror', error => errors.push(error.message));
    await watchSocket(page);
    await page.goto('https://localhost:44444/history');
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in'}).click();
    const draft = page.locator('#draft'), send = page.locator('#send'), status = page.locator('#send-status');
    const row = text => page.locator('#history-messages tbody tr').filter({hasText: text});
    const failure = page.locator('tr[data-send-state="failed"] .submission-detail');
    const lastRefusal = () => failure.last();
    await expect(send).toBeEnabled();
    const submit = async text => { await draft.fill(text); await send.click(); };
    const initial = await fixture('frames');
    for (const text of ['/unknown test', '/nick', '/nick two names', '/nick a,b', '/nick #channel', '/nick a*']) {
      await submit(text); await expect(status).toContainText(/Unknown command|valid nickname/);
      await expect(draft).toHaveValue(text);
    }
    assert.deepEqual(await fixture('frames'), initial, 'Invalid composer command reached IRC');
    await submit('//nick Alice'); await expect(lastRefusal()).toContainText('Action refused');
    await draft.fill('replacement'); await row('/nick Alice').getByRole('button', {name: 'Use text as draft'}).click();
    await expect(draft).toHaveValue('//nick Alice'); await send.click();
    await expect(row('/nick Alice').filter({has: page.locator('.submission-warning')})).toHaveCount(2);
    await page.reload(); await expect(send).toBeEnabled();
    await draft.fill('another replacement'); await page.locator('[data-recover-id]').first().click();
    await expect(draft).toHaveValue('//nick Alice');
    const apiId = await page.evaluate(async () => {
      const form = document.getElementById('composer'), id = crypto.randomUUID().replaceAll('-', '');
      await window.SudaLive.request('submission.send', {server: form.dataset.server, conversation: form.elements.conversation.value, id, text: '/nick APILiteral'});
      return id;
    });
    const apiRecovery = page.locator('tr[data-submission-id="' + apiId + '"]');
    await expect(apiRecovery).toBeVisible(); await apiRecovery.getByRole('button').click();
    await expect(draft).toHaveValue('//nick APILiteral'); await send.click();
    await expect(row('/nick APILiteral').filter({has: page.locator('.submission-warning')})).toHaveCount(2);
    // A current saved plain attempt retains its typed identity and literal composer input during lookup recovery.
    await page.evaluate(id => {
      const key = (() => { const form = document.getElementById('composer'); return 'SudaGureumDraft:0.9:' + JSON.stringify([form.dataset.account, form.dataset.server, form.dataset.kind, form.elements.conversation.value]); })();
      const saved = JSON.parse(sessionStorage.getItem(key));
      const form = document.getElementById('composer');
      saved.pending = {id, server: form.dataset.server, conversation: form.elements.conversation.value,
        kind: form.dataset.kind, target: form.dataset.target, operation: 'submission.send',
        payload: '/nick APILiteral', text: '//nick APILiteral', revision: saved.revision};
      saved.draft = '//nick APILiteral'; sessionStorage.setItem(key, JSON.stringify(saved));
    }, apiId);
    await page.reload(); await expect(send).toBeEnabled();
    await expect(draft).toHaveValue('//nick APILiteral');
    await send.click(); await expect(row('/nick APILiteral').filter({has: page.locator('.submission-warning')})).toHaveCount(3);
    await row('/nick APILiteral').last().getByRole('button', {name: 'Use text as draft'}).click(); await expect(draft).toHaveValue('//nick APILiteral');
    await submit('an embedded /nick stays text'); await expect(draft).toHaveValue('');
    await submit('/away Back after  lunch'); await expect(status).toHaveText('IRC confirmed away status.');
    await expect(draft).toHaveValue('');
    await submit('/AWAY'); await expect(status).toHaveText('IRC confirmed return from away.');
    await expect(draft).toHaveValue('');
    await submit('/NiCk Taken'); await expect(status).toHaveText('IRC refused the command.');
    await expect(draft).toHaveValue('/NiCk Taken');
    await submit('send under original'); await expect(draft).toHaveValue('');
    await submit('/nick BrowserNick'); await expect(status).toHaveText('IRC confirmed the command.');
    await expect(draft).toHaveValue('');
    await expect(page.locator('#members-list')).toContainText('BrowserNick');
    await submit('/nick Held'); await expect(send).toBeDisabled();
    await draft.fill('newer draft'); await fixture('release');
    await expect(status).toHaveText('IRC confirmed the command.');
    await expect(draft).toHaveValue('newer draft'); await expect(send).toBeEnabled();
    await submit('/nick Held'); await fixture('disconnect');
    await expect(status).toContainText(/unavailable|unconfirmed/);
    await expect(draft).toHaveValue('/nick Held');
    await fixture('reconnected');
    await draft.fill('after IRC recovery'); await expect(send).toBeEnabled(); await send.click();
    await expect(draft).toHaveValue('');
    await submit('/nick Held'); await fixture('pending-control');
    await page.evaluate(() => { window.socketProbe.outage = true; window.socketProbe.connections.at(-1).close(); });
    await expect(status).toContainText(/command unconfirmed/i); await expect(draft).toHaveValue('/nick Held');
    await fixture('release');
    await page.evaluate(() => { window.socketProbe.outage = false; });
    await expect(send).toBeEnabled(); await expect(draft).toHaveValue('/nick Held');
    const frames = await fixture('frames');
    for (const line of ['PRIVMSG #send :an embedded /nick stays text',
                        'PRIVMSG #send :send under original', 'PRIVMSG #send :after IRC recovery'])
      assert.equal(frames.filter(value => value === line).length, 1, line);
    assert.equal(frames.filter(value => value === 'NICK :Held').length, 3, 'Control replayed on reconnect');
    assert.equal(frames.filter(line => line === 'PRIVMSG #send :/nick Alice').length, 2);
    assert.equal(frames.filter(line => line === 'PRIVMSG #send :/nick APILiteral').length, 3);
    assert.ok(!frames.includes('NICK :Alice') && !frames.includes('NICK :APILiteral'), 'Recovered chat became a command');
    for (const echo of [false, true]) {
      await fixture('echo', echo);
      const body = echo ? 'waves with echo' : 'waves without echo';
      await submit('/me ' + body); await expect(draft).toHaveValue('');
      await expect(row('* Held ' + body)).toHaveCount(1);
      await page.reload(); await expect(send).toBeEnabled();
      await expect(row('* Held ' + body)).toHaveCount(1);
    }
    await fixture('echo', true);
    const beforeInvalid = await fixture('frames');
    for (const text of ['/me', '/me ' + '한'.repeat(162) + 'a', 'x'.repeat(496)]) {
      await submit(text); await expect(status).toContainText('IRC byte limit'); await expect(draft).toHaveValue(text);
    }
    assert.deepEqual(await fixture('frames'), beforeInvalid, 'Invalid ACTION reached IRC');
    const newer = await holdSocketFrame(page, 'submission.action');
    await submit('/me newer edit'); await newer.ready(); await draft.fill('keep this newer edit');
    await newer.release(); await expect(send).toBeEnabled(); await expect(draft).toHaveValue('keep this newer edit');
    await page.evaluate(() => { window.socketProbe.drop = 'conversation.batch'; });
    const lost = await holdSocketFrame(page, 'submission.action');
    await submit('/me lost reply'); await lost.ready();
    const saved = await page.evaluate(() => JSON.parse(sessionStorage.getItem((() => { const form = document.getElementById('composer'); return 'SudaGureumDraft:0.9:' + JSON.stringify([form.dataset.account, form.dataset.server, form.dataset.kind, form.elements.conversation.value]); })())));
    assert.equal(saved.pending.operation, 'submission.action'); assert.equal(saved.pending.text, '/me lost reply');
    await page.evaluate(() => { window.socketProbe.outage = true; window.socketProbe.connections.at(-1).close(); });
    await expect(row('lost reply').locator('.submission-detail')).toContainText(/outcome unknown/i);
    await expect(draft).toHaveValue('/me lost reply');
    await page.reload(); await expect(send).toBeEnabled(); await expect(draft).toHaveValue('');
    await expect(row('* Held lost reply')).toHaveCount(1);
    await submit('/me refused action'); await expect(row('refused action').locator('.submission-detail')).toContainText('Action refused');
    await expect(draft).toHaveValue('/me refused action');
    await draft.fill('other draft'); await row('refused action').getByRole('button', {name: 'Use text as draft'}).click();
    await expect(draft).toHaveValue('/me refused action');
    await page.reload(); await expect(send).toBeEnabled();
    await expect(row('refused action').locator('.submission-detail')).toContainText('Action refused');
    await draft.fill('another draft');
    const restoration = await holdSocketFrame(page, 'submission.get');
    await row('refused action').getByRole('button', {name: 'Use text as draft'}).click(); await restoration.ready();
    await draft.fill('newer edit during recovery'); await restoration.release();
    await expect(draft).toHaveValue('newer edit during recovery');
    await row('refused action').getByRole('button', {name: 'Use text as draft'}).click(); await expect(draft).toHaveValue('/me refused action');
    const leadingId = await page.evaluate(async () => {
      const form = document.getElementById('composer'), id = crypto.randomUUID().replaceAll('-', '');
      await window.SudaLive.request('submission.action', {server: form.dataset.server, conversation: form.elements.conversation.value, id, text: '  refused action'});
      return id;
    });
    await page.reload(); await expect(send).toBeEnabled();
    await page.locator('[data-recover-id="' + leadingId + '"]').first().click();
    await expect(draft).toHaveValue('/me   refused action'); await send.click();
    await expect(row('refused action').filter({has: page.locator('.submission-warning')})).toHaveCount(3);
    const leadingFrames = await fixture('frames');
    assert.equal(leadingFrames.filter(line => line === 'PRIVMSG #send :\x01ACTION   refused action\x01').length, 2, 'Recovery stripped ACTION leading spaces');
    const separatorBody = 'unicode\u2028refused action\u2029body';
    const separatorId = await page.evaluate(async body => {
      const form = document.getElementById('composer'), id = crypto.randomUUID().replaceAll('-', '');
      await window.SudaLive.request('submission.action', {server: form.dataset.server, conversation: form.elements.conversation.value, id, text: body});
      return id;
    }, separatorBody);
    await page.reload(); await expect(send).toBeEnabled();
    await page.locator('[data-recover-id="' + separatorId + '"]').first().click();
    await expect(draft).toHaveValue('/me ' + separatorBody); await send.click();
    await expect(row('body').filter({has: page.locator('.submission-warning')})).toHaveCount(2);
    const separatorFrames = await fixture('frames');
    assert.equal(separatorFrames.filter(line => line === 'PRIVMSG #send :\x01ACTION ' + separatorBody + '\x01').length, 2,
      'Recovered ACTION changed valid Unicode line or paragraph separators');
    const afterActions = await fixture('frames');
    for (const body of ['waves with echo', 'waves without echo', 'newer edit', 'lost reply'])
      assert.equal(afterActions.filter(line => line === 'PRIVMSG #send :\x01ACTION ' + body + '\x01').length, 1, 'ACTION replayed: ' + body);
    assert.deepEqual(errors, []);
    process.stderr.write('PASS: composer slash and nickname wire flows, refusal, newer edits and IRC-only recovery\n');
  } finally { await browser.close(); lines.close(); }
})().catch(error => { console.error(error); lines.close(); process.exitCode = 1; });
