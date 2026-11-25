const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const browser = await chromium.launch({channel: process.argv[2]});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const page = await context.newPage();
        await page.goto('https://localhost:44444/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        const channel = name => page.locator('#channel-list a').filter({hasText: name});
        await channel('#send').click();
        await page.locator('#draft').fill('keep this draft');
        const join = page.locator('form[action="/join"]').filter({has: page.locator('input[name="name"]:not([type="hidden"])')});
        await join.locator('input[name="name"]').fill('#browser');
        await join.getByRole('button').click();
        await expect(page.locator('#send')).toBeEnabled();
        await expect(page.locator('#draft')).toHaveValue('');

        let release, sent;
        const hold = new Promise(resolve => { release = resolve; });
        const submitted = new Promise(resolve => { sent = resolve; });
        await page.route('**/send', async route => {
            const response = await route.fetch();
            sent();
            await hold;
            await route.fulfill({response});
        }, {times: 1});
        await page.locator('#draft').fill('message in new channel');
        await page.locator('#send').click();
        try {
            await submitted;
            await channel('#send').click();
            await expect(page.locator('#draft')).toHaveValue('keep this draft');
            await expect(page.locator('tbody')).not.toContainText('message in new channel');
        } finally {
            release();
        }
        await channel('#browser').click();
        await expect(page.locator('tbody pre').filter({hasText: 'message in new channel'})).toHaveCount(1);
        await expect(page.locator('#draft')).toHaveValue('');
        console.log('PASS: web join, delayed send response, channel switching and independent drafts');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
