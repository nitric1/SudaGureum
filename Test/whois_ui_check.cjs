// Offline DOM check of the actual history.js WHOIS handler. No application/socket is opened.
const assert = require('node:assert/strict');
const path = require('node:path');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
(async () => {
  const browser = await chromium.launch({channel: 'chrome', headless: true});
  try {
    const context = await browser.newContext();
    await context.route('**/*', route => route.abort());
    const page = await context.newPage(), errors = [];
    page.on('pageerror', error => errors.push(error.message));
    await page.setContent('<ul id="members-list"><li class="member-row" data-member="original"><span class="member-actions"><button class="member-whois">WHOIS</button></span></li></ul><section id="member-whois" hidden><p id="whois-status"></p><dl id="whois-details"></dl></section><form action="/logout"><button>Sign out</button></form>');
    await page.evaluate(() => {
      for (const name of ['localStorage', 'sessionStorage', 'indexedDB'])
        Object.defineProperty(window, name, {get() { throw new Error('WHOIS touched persistent storage'); }});
      window.SudaRoster = {current: true, snapshot: {server: 'server', channel: '1', generation: 'view', membership: '2',
        mapping_generation: '0', members: [{nickname: 'Peer', member: 'original'}]}};
      window.SudaChannelControls = {binding: {server:'server',channel:'1',generation:'view',join:'current-join'}};
      window.requests = [];
      window.SudaLive = {request: (op, params) => new Promise((resolve, reject) => window.requests.push({op, params, resolve, reject}))};
      document.querySelector('form').addEventListener('submit', event => event.preventDefault());
    });
    await page.addScriptTag({path: path.resolve(__dirname, '../Web/static/history.js')});
    const click = () => page.locator('.member-whois').click();
    await click(); await click();
    assert.equal(await page.evaluate(() => requests.length), 1);
    const params = await page.evaluate(() => requests[0].params);
    assert.deepEqual(params, {server: 'server', channel: '1', generation: 'view', membership: '2', member: 'original'});
    await page.evaluate(() => requests[0].resolve({...requests[0].params,
      whois: {nickname: 'Peer', username: 'private-user', hostname: 'private-host', realname: '<script>private-real</script>', account: 'private-account'}}));
    await expect(page.locator('#whois-details')).toContainText('<script>private-real</script>');
    await expect(page.locator('#whois-details script')).toHaveCount(0);
    await click();
    assert.equal(await page.evaluate(() => requests.length), 2);
    await page.evaluate(() => {
      SudaRoster.snapshot.members = [{nickname: 'Peer', member: 'replacement'}];
      document.querySelector('.member-row').dataset.member = 'replacement';
      document.dispatchEvent(new CustomEvent('sudagureum:roster-stale'));
      requests[1].resolve({...requests[1].params, whois: {nickname: 'Peer', username: 'late-user', hostname: 'late-host', realname: 'late-private'}});
    });
    await expect(page.locator('#member-whois')).toBeHidden();
    await expect(page.locator('#whois-details')).toBeEmpty();
    await click();
    assert.equal(await page.evaluate(() => requests[2].params.member), 'replacement');
    await page.evaluate(() => requests[2].resolve({...requests[2].params,
      whois: {nickname: 'Peer', username: 'new-user', hostname: 'new-host', realname: 'new-private'}}));
    await expect(page.locator('#whois-details')).toContainText('new-private');
    await page.getByRole('button', {name: 'Sign out'}).click();
    await expect(page.locator('#member-whois')).toBeHidden();
    await expect(page.locator('#whois-details')).toBeEmpty();
    assert.deepEqual(errors, []);
    await context.close();
  } finally { await browser.close(); }
  console.log('PASS: offline actual WHOIS UI text rendering, repeated clicks, stale token/reply, replacement, logout and no storage access');
})().catch(error => { console.error(error); process.exitCode = 1; });
