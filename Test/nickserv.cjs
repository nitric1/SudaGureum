const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const [channel, port] = process.argv.slice(2);
    const browser = await chromium.launch({channel});
    try {
        const url = 'https://localhost:44444';
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const [name, value] = process.env.SUDA_TEST_SESSION.split('=');
        await context.addCookies([{name, value, url, secure: true, httpOnly: true}]);
        const tab = await context.newPage();
        await tab.goto(url + '/servers');
        const add = tab.locator('form[action="/server/add"]');
        await add.getByLabel('Display name').fill('Network B');
        await add.getByLabel('Host').fill('127.0.0.1');
        await add.getByLabel('Port', {exact: true}).fill(port);
        await add.getByLabel('Use TLS').uncheck();
        await add.getByLabel('Preferred nickname').fill('OtherNick');
        await add.getByLabel('NickServ account').fill('OtherAccount');
        await add.getByLabel('NickServ password', {exact: true}).fill(process.env.SUDA_TEST_SECRET);
        await add.getByRole('button').click();

        const form = page => page.locator('#server-list > li').filter({
            has: page.getByRole('heading', {name: 'Network B'})
        }).locator('form[action="/server/edit"]');
        const edit = form(tab);
        await expect(edit.locator('[data-nickserv-password-status]')).toHaveText('Set');
        await expect(edit.getByLabel('NickServ password', {exact: true})).toHaveValue('');
        expect(await tab.content()).not.toContain(process.env.SUDA_TEST_SECRET);

        const stale = await context.newPage();
        await stale.goto(tab.url());
        await form(stale).getByLabel('NickServ account').fill('StaleAccount');
        await edit.getByLabel('Remove saved NickServ password').check();
        await edit.getByRole('button').click();
        await expect(edit.locator('[data-nickserv-password-status]')).toHaveText('Not set');
        // Let the other tab poll the new state while retaining its pending edit and revision.
        await expect(form(stale).locator('[data-nickserv-password-status]')).toHaveText('Not set', {timeout: 10000});
        const conflict = stale.waitForResponse(r => r.url() === url + '/server/edit');
        await form(stale).getByRole('button').click();
        expect((await conflict).status()).toBe(409);
        await tab.reload();
        await expect(edit.getByLabel('NickServ account')).toHaveValue('OtherAccount');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
