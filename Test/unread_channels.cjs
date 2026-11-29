const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const [browserChannel, name, first, second, latest] = process.argv.slice(2);
    const browser = await chromium.launch({channel: browserChannel});
    try {
        const page = await browser.newPage({ignoreHTTPSErrors: true, viewport: {width: 1200, height: 1400}});
        const origin = 'https://localhost:44444';
        await page.goto(origin + '/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        await page.getByRole('link', {name: 'Unread channels', exact: true}).click();
        const row = id => page.locator('#unread-list [data-channel-id="' + id + '"]');
        await expect(row(first).getByRole('link')).toHaveText(name + ' / #dev');
        await expect(row(second).getByRole('link')).toHaveText('Network B / #dev');
        await expect(row(first).locator('[data-count]')).toHaveAttribute('data-count', '2');
        await expect(row(second).locator('[data-count]')).toHaveAttribute('data-count', '3');
        const history = await row(second).getByRole('link').getAttribute('href');
        await page.goto(origin + history + '&before=' + latest);
        await expect(page.locator('tbody')).toContainText('first on B');
        await page.waitForResponse(response => response.url().includes('/updates?'));
        await page.getByRole('link', {name: 'Unread channels', exact: true}).click();
        await expect(row(second).locator('[data-count]')).toHaveAttribute('data-count', '3');
        await row(second).getByRole('link').click();
        await expect(page.locator('tbody')).toContainText('third on B');
        await page.evaluate(() => window.scrollTo(0, document.documentElement.scrollHeight));
        await expect(page.locator('[data-unread-channel="' + second + '"]')).toHaveAttribute('data-count', '0', {timeout: 12000});
        await page.getByRole('link', {name: 'Unread channels', exact: true}).click();
        await expect(row(second)).toHaveCount(0);
        await expect(row(first).locator('[data-count]')).toHaveAttribute('data-count', '2');
        console.log('PASS: earlier history preserves unread progress and the live end clears only the stopped conversation');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
