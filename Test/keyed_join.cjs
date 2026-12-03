const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const browser = await chromium.launch({channel: process.argv[2]});
    try {
        const page = await browser.newPage({ignoreHTTPSErrors: true});
        await page.goto('https://localhost:44444/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        const form = page.locator('form[action="/join"]').filter({has: page.locator('input[name="name"]:not([type="hidden"])')});
        const disclosure = form.locator('xpath=ancestor::details[1]');
        if (await disclosure.count() && await disclosure.getAttribute('open') === null)
            await disclosure.locator(':scope > summary').click();
        await form.locator('[name="name"]').fill('#browser-key');
        await form.locator('input[type="password"]').fill(process.env.SUDA_WRONG_KEY);
        await form.getByRole('button').click();
        await expect(page.locator('#membership-status')).toContainText(/key/i, {timeout: 12000});
        await page.getByRole('link', {name: 'Review channel join'}).click();
        const retry = page.locator('form[data-join-channel]:visible').filter({has: page.locator('[name="name"][value="#browser-key"]')});
        await retry.locator('input[type="password"]').fill(process.env.SUDA_CORRECT_KEY);
        await retry.getByRole('button').click();
        await expect(page.locator('#membership-status')).toHaveText('Joined', {timeout: 12000});
        await expect(page.locator('#send')).toBeEnabled();
        const stored = await page.evaluate(() => JSON.stringify([sessionStorage, localStorage]));
        for (const key of [process.env.SUDA_WRONG_KEY, process.env.SUDA_CORRECT_KEY]) {
            if ((page.url() + stored + await page.content()).includes(key)) throw new Error('The browser retained or displayed a channel key');
        }
        console.log('PASS: keyed Join and Retry forms, confirmed membership and private browser storage');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
