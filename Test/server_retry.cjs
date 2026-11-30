const assert = require('node:assert/strict');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const [channel, a, b] = process.argv.slice(2);
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const first = await context.newPage();
        await first.goto('https://localhost:44444/');
        await first.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await first.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await first.getByRole('button', {name: 'Sign in'}).click();
        const tabs = [first, await context.newPage()];
        const controls = [];
        for (const tab of tabs) {
            await tab.goto('https://localhost:44444/servers');
            const row = key => tab.locator('#server-list li').filter({has: tab.locator(
                'form[action="/server/rename"] input[name="server"][value="' + key + '"]')});
            const retry = row(a).getByRole('button', {name: 'Retry', exact: true});
            await expect(retry).toBeVisible();
            await expect(row(b).getByRole('button', {name: 'Retry', exact: true})).toBeHidden();
            controls.push({tab, retry, status: row(a).locator('[data-connection-status]')});
        }
        // Hold both form submissions until each tab has acted on the same eligible state.
        const tokens = [];
        let release;
        const bothSubmitted = new Promise(resolve => { release = resolve; });
        await context.route('**/server/retry', async route => {
            tokens.push(new URLSearchParams(route.request().postData()).get('retry_token'));
            if (tokens.length === 2) release();
            await bothSubmitted;
            await route.continue();
        });
        try {
            await Promise.all([
                ...controls.map(({retry}) => retry.click({timeout: 10000})),
                expect.poll(() => tokens.length, {timeout: 10000}).toBe(2)
            ]);
        } finally { release(); }
        assert.ok(tokens[0]);
        assert.deepEqual(tokens, [tokens[0], tokens[0]]);
        for (const {tab, retry, status} of controls) {
            await tab.bringToFront();
            await expect(status).toHaveText('Connected', {timeout: 10000});
            await expect(retry).toBeHidden();
        }
        console.log('PASS: Retry on two tabs reconnects the affected profile and clears its action');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
