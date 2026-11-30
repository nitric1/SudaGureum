const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchLiveView} = require('./live_view.cjs');
const {holdSocketFrame} = require('./hold_socket.cjs');

async function run() {
    const [chrome, first, second] = process.argv.slice(2);
    const origin = 'https://localhost:44444';
    const browser = await chromium.launch({channel: chrome});
    const input = readline.createInterface({input: process.stdin});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const [name, value] = process.env.SUDA_TEST_SESSION.split('=');
        await context.addCookies([{name, value, url: origin, secure: true, httpOnly: true}]);
        const history = await context.newPage(), mentions = await context.newPage();
        const quietHistory = await watchLiveView(history), quietMentions = await watchLiveView(mentions);
        await history.goto(origin + '/history?channel=' + first);
        await mentions.goto(origin + '/unread-channels');
        await expect(history.locator('tbody')).toContainText('sent from 0.4');
        await expect(mentions.locator('#unread-list [data-channel-id="' + second + '"]')).toContainText('Unread: 1');
        await Promise.all([quietHistory(), quietMentions()]);
        await mentions.goto(origin + '/mentions');
        await expect(mentions.locator('#mention-list')).toContainText('OtherNick: saved on 0.4');
        const commands = input[Symbol.asyncIterator]();
        const line = commands.next();
        console.log('ready');
        assert.equal((await line).value, 'continue');
        for (const text of ['live peer on A', 'independent reply', 'A after web disconnect'])
            await expect(history.getByText(text, {exact: true}).and(history.locator('tbody pre'))).toHaveCount(1);
        const target = mentions.getByRole('link', {name: /OtherNick: new on B/});
        const url = new URL(await target.getAttribute('href'), origin);
        assert.equal(url.searchParams.get('channel'), second);
        await target.click();
        await expect(mentions.locator('tr:target')).toContainText('OtherNick: new on B');
        await mentions.getByRole('link', {name: 'Refresh to latest'}).click();
        await mentions.evaluate(() => window.scrollTo(0, document.documentElement.scrollHeight));
        await expect(history.locator('[data-unread-channel="' + second + '"]')).toHaveAttribute('data-count', '0');

        await history.bringToFront();
        const held = await holdSocketFrame(history, 'submission.send');
        await history.locator('#draft').fill('unconfirmed on A');
        await history.locator('#send').click();
        await held.ready();
        await history.evaluate(() => {
            window.socketProbe.outage = true;
            window.socketProbe.connections.at(-1).close();
        });
        console.log('interrupt A');
        assert.equal((await commands.next()).value, 'recover');
        await history.evaluate(() => {
            window.socketProbe.outage = false;
            window.dispatchEvent(new Event('online'));
        });
        await expect(history.locator('#send-status')).toContainText(/unknown/i, {timeout: 15000});
        await expect(history.locator('tbody tr').filter({hasText: 'unconfirmed on A'})).toContainText(/unknown/i);
        await expect(history.locator('#draft')).toHaveValue('unconfirmed on A');
        await expect(mentions.locator('tbody')).toContainText('B stayed connected');
    } finally {
        input.close();
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
