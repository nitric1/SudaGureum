const {writeFile} = require('node:fs/promises');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');

async function run() {
    const [channel, room, peer, chatId, marker] = process.argv.slice(2);
    const origin = 'https://127.0.0.1:44444';
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true, viewport: {width: 1200, height: 900}});
        const [name, value] = process.env.SUDA_TEST_SESSION.split('=');
        await context.addCookies([{name, value, url: origin, secure: true, httpOnly: true}]);
        const page = await context.newPage();
        await watchSocket(page);
        await page.goto(origin + '/history?conversation=' + peer);
        await readySocket(page);
        const direct = page.locator('tr[data-entry-kind="notice"]');
        await expect(direct).toContainText('Notice · Incoming');
        await expect(direct).toContainText('Bob');
        await expect(direct.locator('pre')).toHaveText('private while offline');
        const opened = await page.evaluate(() => window.socketProbe.latest['conversation.open'].data.position.history_view);
        expect(opened).toBe('messages_and_notices');
        await writeFile(marker, '');
        const live = page.locator('tr[data-entry-kind="notice"]').last();
        await expect(live).toContainText('Notice · Incoming');
        await expect(live.locator('pre')).toHaveText('live <b>& notice');
        await expect(live.locator('pre b')).toHaveCount(0);
        await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
        const acknowledgements = await page.evaluate(() => window.socketProbe.requests.filter(
            request => request.op === 'conversation.read'));
        expect(acknowledgements).toEqual([]);

        await page.goto(origin + '/history?conversation=' + room);
        await readySocket(page);
        await expect(page.locator('tr[data-entry-kind="notice"]').last().locator('pre')).toHaveText('entry 103');
        await expect.poll(() => page.evaluate(() => window.socketProbe.requests.filter(
            request => request.op === 'conversation.read').map(request => request.params.displayed))).toContain(chatId);
        await page.reload();
        await readySocket(page);
        await expect(page.locator('tr[data-entry-kind="notice"]').last()).toContainText('Notice · Incoming');
        if (await page.evaluate(() => window.socketProbe.requests.some(
            request => request.op === 'conversation.read' &&
                document.querySelector('[data-archive-id="' + request.params.displayed + '"][data-entry-kind="notice"]'))))
            throw new Error('Browser acknowledged a notice');
    } finally {
        await browser.close();
    }
}
run().catch(error => { console.error(error); process.exitCode = 1; });
