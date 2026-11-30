const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const [channel, port, phase] = process.argv.slice(2);
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const url = 'https://localhost:44444';
        const [name, value] = process.env.SUDA_TEST_SESSION.split('=');
        await context.addCookies([{name, value, url, secure: true, httpOnly: true}]);
        const tab = await context.newPage();
        await tab.goto(url + '/servers');
        const profile = page => page.locator('#server-list > li').filter({has: page.getByRole('heading', {name: 'Protected'})});
        const row = profile(tab);
        const edit = row.locator('form[action="/server/edit"]');
        const password = edit.getByLabel('Server password');
        const save = edit.getByRole('button', {name: 'Save connection settings'});
        if (phase === 'clear') {
            await expect(row.locator('[data-password-status]')).toHaveText('Set');
            await expect(password).toHaveValue('');
            await edit.getByLabel('Remove saved password').check();
            await save.click();
            await expect(row.locator('[data-password-status]')).toHaveText('Not set');
            await expect(row.locator('[data-connection-status]')).toHaveText('Connected');
            return;
        }
        const add = tab.locator('form[action="/server/add"]');
        await add.getByLabel('Display name').fill('Protected');
        await add.getByLabel('Host').fill('localhost');
        await add.getByLabel('Port', {exact: true}).fill(port);
        await add.getByLabel('Preferred nickname').fill('PasswordBot');
        await add.getByLabel('Server password').fill(process.env.SUDA_TEST_WRONG);
        await add.getByRole('button').click();
        await expect(password).toHaveValue('');
        await row.getByRole('button', {name: 'Connect', exact: true}).click();
        await expect(row.locator('[data-connection-status]')).toHaveText('Needs attention', {timeout: 12000});
        await expect(row.locator('[data-connection-diagnostic]')).toContainText(/server password/i);
        const stale = await context.newPage();
        await stale.goto(tab.url());
        const otherEdit = profile(stale).locator('form[action="/server/edit"]');
        await otherEdit.getByLabel('Remove saved password').check();
        await password.fill(process.env.SUDA_TEST_CORRECT);
        await save.click();
        const conflict = stale.waitForResponse(r => r.url() === url + '/server/edit' && r.request().method() === 'POST');
        await otherEdit.getByRole('button').click();
        expect((await conflict).status()).toBe(409);
        await row.getByRole('button', {name: 'Retry', exact: true}).click();
        await expect(row.locator('[data-connection-status]')).toHaveText('Connected', {timeout: 12000});
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
