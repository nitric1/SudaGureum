const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, holdSocketFrame} = require('./hold_socket.cjs');

async function run() {
    const [channel, source] = process.argv.slice(2);
    const origin = 'https://127.0.0.1:44444';
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const [name, value] = process.env.SUDA_TEST_SESSION.split('=');
        await context.addCookies([{name, value, url: origin, secure: true, httpOnly: true}]);
        const page = await context.newPage();
        await watchSocket(page);
        const sourceUrl = origin + '/history?conversation=' + source;
        await page.goto(sourceUrl);
        const draft = page.locator('#draft'), send = page.locator('#send'), status = page.locator('#send-status');
        const submit = async (text, method = 'click') => {
            await draft.fill(text);
            await expect(send).toBeEnabled();
            if (method === 'enter') await draft.press('Enter');
            else await send.click();
        };
        await submit('/NOTICE BrowserPeer one', 'enter');
        await expect(status).toContainText('Notice written to IRC. Delivery is unconfirmed.');
        await expect(draft).toHaveValue('');
        await expect(page).toHaveURL(sourceUrl);
        const destinationLink = status.getByRole('link', {name: 'Open notice history for BrowserPeer'});
        const destination = await destinationLink.getAttribute('href');
        await destinationLink.click();
        await expect(page).toHaveURL(origin + destination);
        const row = page.locator('tr[data-entry-kind="notice"]').last();
        await expect(row).toContainText('Notice · Outgoing');
        await expect(row.locator('pre')).toHaveText('one');
        await page.goto(sourceUrl);

        await submit('/notice NickServ rejected');
        await expect(status).toContainText('rejected');
        await expect(draft).toHaveValue('/notice NickServ rejected');

        await submit('/notice BrowserPeer browser archive failure');
        await expect(status).toContainText('History could not be saved.');
        await expect(draft).toHaveValue('/notice BrowserPeer browser archive failure');
        await expect(status.getByRole('link')).toHaveCount(0);

        const delayed = await holdSocketFrame(page, 'irc.notice');
        await submit('/notice BrowserPeer slow');
        await delayed.ready();
        await draft.fill('a newer draft');
        await delayed.release();
        await expect(status).toContainText('Notice written');
        await expect(draft).toHaveValue('a newer draft');

        const lost = await holdSocketFrame(page, 'irc.notice');
        const text = '/notice BrowserPeer explicit repeat';
        await submit(text);
        await lost.ready();
        await page.evaluate(() => window.socketProbe.connections.at(-1).close());
        await expect(status).toContainText('Notice outcome unconfirmed.');
        await expect(draft).toHaveValue(text);
        await expect(send).toBeEnabled({timeout: 12000});
        await expect.poll(() => page.evaluate(() => window.socketProbe.requests.filter(
            request => request.op === 'irc.notice' && request.params.text === 'explicit repeat').length)).toBe(1);
        await page.reload();
        await expect(draft).toHaveValue(text);
        await submit(text);
        await expect(status).toContainText('Notice written');
        await status.getByRole('link').click();
        await expect(page.locator('tr[data-entry-kind="notice"] pre').filter({hasText: 'explicit repeat'})).toHaveCount(2);
    } finally {
        await browser.close();
    }
}
run().catch(error => { console.error(error); process.exitCode = 1; });
