const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket, holdSocketFrame} = require('./hold_socket.cjs');

async function run() {
    const browser = await chromium.launch({channel: process.argv[2]});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const page = await context.newPage();
        await watchSocket(page);
        await page.goto('https://localhost:44444/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        const channel = name => page.locator(':is(#channel-list, #workspace-catalog) a').filter({hasText: name});
        await channel('#send').click();
        await page.locator('#draft').fill('keep this draft');
        const join = page.locator('form[action="/join"]').filter({has: page.locator('input[name="name"]:not([type="hidden"])')});
        const disclosure = join.locator('xpath=ancestor::details[1]');
        if (await disclosure.count() && await disclosure.getAttribute('open') === null)
            await disclosure.locator(':scope > summary').click();
        await expect(join.locator('input[name="name"]')).toBeVisible();
        await join.locator('input[name="name"]').fill('#browser');
        await join.getByRole('button').click();
        await expect(page.locator('#send')).toBeEnabled();
        await expect(page.locator('#draft')).toHaveValue('');

        await readySocket(page);
        const held = await holdSocketFrame(page, 'submission.send');
        await page.locator('#draft').fill('message in new channel');
        await page.locator('#send').click();
        try {
            await held.ready();
            await channel('#send').click();
            await expect(page.locator('#draft')).toHaveValue('keep this draft');
            await expect(page.locator('#history-log')).not.toContainText('message in new channel');
        } finally {
            await held.release();
        }
        await channel('#browser').click();
        await expect(page.locator('#history-messages tbody pre').filter({hasText: 'message in new channel'})).toHaveCount(1);
        await expect(page.locator('#draft')).toHaveValue('');
        console.log('PASS: web join, delayed send response, channel switching and independent drafts');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
