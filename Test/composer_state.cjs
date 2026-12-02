const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout: 15000});
const input = readline.createInterface({input: process.stdin})[Symbol.asyncIterator]();
async function fixture(command, ...args) {
  process.stdout.write(JSON.stringify([command, ...args]) + '\n');
  const answer = await input.next(); assert.ok(!answer.done, 'IRC fixture stopped'); return JSON.parse(answer.value);
}
(async () => {
  const browser = await chromium.launch({channel: process.argv[2] || 'chrome'});
  try {
    const page = await browser.newPage({ignoreHTTPSErrors: true, viewport: {width: 1280, height: 800}});
    await watchSocket(page);
    const errors = []; page.on('pageerror', error => errors.push(error.message));
    await page.goto('https://localhost:44444/history');
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password', {exact: true}).fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in', exact: true}).click();
    const composer = page.locator('#composer'), notices = page.locator('#composer-notices');
    const send = page.locator('#send'), draft = page.locator('#draft');
    await expect(send).toBeEnabled();
    const server = await composer.getAttribute('data-server');
    const conversation = await composer.locator('[name=conversation]').inputValue();
    await readySocket(page, 'account.open'); await readySocket(page);
    await expect(notices).toBeHidden(); assert.equal(await notices.evaluate(node => node.getBoundingClientRect().height), 0);
    await expect(page.locator('#send-availability')).toBeHidden();
    await expect(page.locator('#live-status')).toHaveClass('visually-hidden');
    await expect(page.locator('#composer .command-help')).toHaveCount(0);
    await expect(page.locator('#workspace-details .command-help')).toHaveCount(1);
    const idleHeight = await page.locator('.workspace-composer').evaluate(node => node.getBoundingClientRect().height);
    const inputHeight = await page.locator('.compose-line').evaluate(node => node.getBoundingClientRect().height);
    assert.ok(idleHeight <= inputHeight + 16, 'Healthy idle composer should occupy one row');
    await draft.fill('draft preserved across web-only outage');
    const before = await fixture('checkpoint');
    await page.evaluate(() => { window.socketProbe.outage = true; window.socketProbe.connections.at(-1).close(); });
    await expect(send).toBeDisabled(); await expect(draft).toBeEditable();
    await expect(notices).toBeHidden(); await expect(page.locator('#live-status')).toContainText(/Live updates paused|Connecting to live/);
    await draft.fill('newer edit during web-only outage');
    assert.deepEqual(await fixture('checkpoint'), before, 'WSS outage changed IRC or dispatched text');
    await page.evaluate(() => { window.socketProbe.outage = false; window.dispatchEvent(new Event('online')); });
    await expect(send).toBeEnabled(); await expect(notices).toBeHidden();
    await expect(draft).toHaveValue('newer edit during web-only outage');
    assert.deepEqual(await fixture('checkpoint'), before, 'Reconnect replayed a send');
    await fixture('part', conversation);
    await expect(notices).toContainText('You left #send. Rejoin to send messages.'); await expect(send).toBeDisabled();
    await draft.fill('/nick NewNick'); await expect(send).toBeEnabled();
    await draft.fill('/query Peer'); await expect(send).toBeEnabled();
    await draft.fill('/me waiting'); await expect(send).toBeDisabled();
    await fixture('server', server, 'stop');
    await expect(notices).toContainText('Disconnected from '); await expect(notices).toContainText('Connection state: stopped.');
    await expect(notices).toContainText('You left #send. Rejoin to send messages.');
    await fixture('server', server, 'connect');
    await expect(notices).toContainText('Connecting to '); await expect(notices).toContainText('You left #send. Rejoin to send messages.');
    await expect(send).toBeDisabled(); await expect(draft).toHaveValue('/me waiting');
    await fixture('release-registration');
    await expect(notices).not.toContainText('Connecting to '); await expect(notices).toContainText('You left #send.');
    await notices.getByRole('button', {name: 'Rejoin channel', exact: true}).click();
    await expect(page.locator('#workspace-details')).toHaveAttribute('open', '');
    const key = page.locator('#rejoin-channel input[name=key]'); await expect(key).toBeFocused();
    await key.fill('fixture-key'); await page.locator('#rejoin-channel button').click();
    await expect(send).toBeEnabled(); await expect(draft).toHaveValue('/me waiting'); await expect(notices).toBeHidden();
    await page.reload(); await expect(send).toBeEnabled(); await expect(draft).toHaveValue('/me waiting');
    const refused = await fixture('join-refused');
    await page.goto('https://localhost:44444/history?conversation=' + refused);
    await expect(notices).toContainText('Join refused'); await expect(notices).toContainText('The channel key is missing or incorrect.');
    await expect(send).toBeDisabled(); await expect(draft).toBeEditable();
    await expect(notices.getByRole('link', {name: 'Review channel join'})).toHaveAttribute('href', '/channels');
    assert.ok(!errors.length, errors.join('\n'));
    assert.equal(await page.evaluate(() => window.socketProbe.requests.some(request => /typing/i.test(request.op))), false);
  } finally { await browser.close(); }
})().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => process.exit());


