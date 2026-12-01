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
    await expect(send).toBeEnabled();
    const submit = async text => { await draft.fill(text); await send.click(); };
    const initial = await fixture('frames');
    for (const text of ['/unknown test', '/nick', '/nick two names', '/nick a,b', '/nick #channel', '/nick a*']) {
      await submit(text); await expect(status).toContainText(/Unknown command|valid nickname/);
      await expect(draft).toHaveValue(text);
    }
    assert.deepEqual(await fixture('frames'), initial, 'Invalid composer command reached IRC');
    await submit('//nick Alice'); await expect(draft).toHaveValue('');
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
    const frames = await fixture('frames');
    for (const line of ['PRIVMSG #send :/nick Alice', 'PRIVMSG #send :an embedded /nick stays text',
                        'PRIVMSG #send :send under original', 'PRIVMSG #send :after IRC recovery'])
      assert.equal(frames.filter(value => value === line).length, 1, line);
    assert.equal(frames.filter(value => value === 'NICK :Held').length, 2, 'Control replayed on reconnect');
    const row = text => page.locator('#history-messages tbody tr').filter({hasText: text});
    for (const echo of [false, true]) {
      await fixture('echo', echo);
      const body = echo ? 'waves with echo' : 'waves without echo';
      await submit('/me ' + body); await expect(draft).toHaveValue('');
      await expect(row('* Collector ' + body)).toHaveCount(1);
      await page.reload(); await expect(send).toBeEnabled();
      await expect(row('* Collector ' + body)).toHaveCount(1);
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
    const saved = await page.evaluate(() => JSON.parse(sessionStorage.getItem('SudaGureumDraft:' + document.getElementById('composer').dataset.scope)));
    assert.equal(saved.pending.operation, 'submission.action'); assert.equal(saved.pending.text, '/me lost reply');
    await page.evaluate(() => { window.socketProbe.outage = true; window.socketProbe.connections.at(-1).close(); });
    await expect(status).toContainText(/outcome unknown/i); await expect(draft).toHaveValue('/me lost reply');
    await page.reload(); await expect(send).toBeEnabled(); await expect(draft).toHaveValue('');
    await expect(row('* Collector lost reply')).toHaveCount(1);
    await submit('/me refused action'); await expect(status).toContainText('Action refused');
    await expect(draft).toHaveValue('/me refused action');
    await draft.fill('other draft'); await page.locator('#recover-attempt').click();
    await expect(draft).toHaveValue('/me refused action');
    await page.reload(); await expect(send).toBeEnabled();
    await expect(page.getByRole('region', {name: 'Send attempts', exact: true})).toContainText('/me refused action');
    await draft.fill('another draft');
    await page.locator('[data-recover-id]').first().click(); await expect(draft).toHaveValue('/me refused action');
    const afterActions = await fixture('frames');
    for (const body of ['waves with echo', 'waves without echo', 'newer edit', 'lost reply'])
      assert.equal(afterActions.filter(line => line === 'PRIVMSG #send :\x01ACTION ' + body + '\x01').length, 1, 'ACTION replayed: ' + body);
    assert.deepEqual(errors, []);
    process.stderr.write('PASS: composer slash and nickname wire flows, refusal, newer edits and IRC-only recovery\n');
  } finally { await browser.close(); lines.close(); }
})().catch(error => { console.error(error); lines.close(); process.exitCode = 1; });
