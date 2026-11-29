const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const [channel, first, second] = process.argv.slice(2);
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const page = await context.newPage();
        await page.goto('https://localhost:44444/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        await page.goto('https://localhost:44444/servers');
        const listTab = await context.newPage();
        await listTab.goto(page.url());
        const add = page.locator('form[action="/server/add"]');
        await add.locator('[name="display_name"]').fill('Browser profile');
        await add.locator('[name="host"]').fill('localhost');
        await add.locator('[name="port"]').fill('6667');
        await add.locator('[name="nickname"]').fill('BrowserNick');
        await add.getByRole('button').click();
        const added = listTab.locator('#server-list > li').filter({has: listTab.getByRole('heading', {name: 'Browser profile'})});
        await expect(added.getByRole('button', {name: 'Connect', exact: true})).toBeVisible({timeout: 12000});
        await expect(added.locator('form[action="/join"] [name="server"]')).toHaveValue(await added.getAttribute('data-server-key'));
        const settings = added.locator('form[action="/server/edit"]');
        await settings.locator('[name="port"]').fill('6699');
        await settings.locator('[name="nickname"]').fill('EditedNick');
        await settings.getByRole('button').click();
        await expect(settings.locator('[name="port"]')).toHaveValue('6699');
        await expect(settings.locator('[name="nickname"]')).toHaveValue('EditedNick');
        await listTab.reload();
        await expect(settings.locator('[name="nickname"]')).toHaveValue('EditedNick');
        await listTab.close();
        await page.goto('https://localhost:44444/history?channel=' + first);
        const select = id => page.locator('#channel-list a[href="/history?channel=' + id + '"]').click();
        await page.locator('#draft').fill('draft for A');
        await select(second);
        await expect(page.locator('#draft')).toHaveValue('');
        await expect(page.locator('tbody')).toContainText('only on B');
        await page.locator('#draft').fill('browser send on B');
        let release, accepted;
        const hold = new Promise(resolve => { release = resolve; });
        const sent = new Promise(resolve => { accepted = resolve; });
        await page.route('**/send', async route => {
            const response = await route.fetch();
            accepted(response.status());
            await hold;
            await route.fulfill({response}).catch(() => {});
        });
        await page.locator('#send').click();
        expect([200, 202]).toContain(await sent);
        try {
            await select(first);
            await expect(page.locator('#draft')).toHaveValue('draft for A');
        } finally {
            release();
        }
        await expect(page.locator('tbody')).not.toContainText('browser send on B');
        await select(second);
        await expect(page.locator('tbody')).toContainText('browser send on B');
        console.log('PASS: Chrome keeps drafts and delayed send responses with the selected server and channel');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
