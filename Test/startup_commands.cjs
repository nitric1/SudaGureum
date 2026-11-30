const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const [channel, phase, key, port] = process.argv.slice(2);
    const browser = await chromium.launch({channel});
    try {
        const url = 'https://localhost:44444';
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const [name, value] = process.env.SUDA_TEST_SESSION.split('=');
        await context.addCookies([{name, value, url, secure: true, httpOnly: true}]);
        const page = await context.newPage();
        await page.goto(url + '/servers');
        const edit = tab => tab.locator('#server-list > li').filter({
            has: tab.locator('form[action="/server/edit"] input[name="server"][value="' + key + '"]')
        }).locator('form[action="/server/edit"]');
        const editor = tab => edit(tab).getByRole('textbox', {name: /Startup commands/});
        const save = tab => edit(tab).getByRole('button').click();
        if (phase === 'add') {
            await editor(page).fill(process.env.SUDA_COMMANDS_A);
            await edit(page).getByLabel('NickServ password', {exact: true}).fill(process.env.SUDA_TEST_SECRET);
            await save(page);
            await page.reload();
            await expect(editor(page)).toHaveValue(process.env.SUDA_COMMANDS_A);
            const add = page.locator('form[action="/server/add"]');
            await add.getByLabel('Display name').fill('Network B');
            await add.getByLabel('Host').fill('127.0.0.1');
            await add.getByLabel('Port', {exact: true}).fill(port);
            await add.getByLabel('Use TLS').uncheck();
            await add.getByLabel('Preferred nickname').fill('OtherNick');
            await add.getByLabel('Startup commands').fill(process.env.SUDA_COMMANDS_B);
            await add.getByRole('button').click();
            await expect(page.getByRole('heading', {name: 'Network B', exact: true})).toBeVisible();
            return;
        }
        const stale = await context.newPage();
        await stale.goto(page.url());
        await editor(stale).fill('MODE Collector +s');
        await editor(page).fill(process.env.SUDA_COMMANDS_NEW);
        const refreshed = stale.waitForResponse(r => r.url().includes('/unread?') && r.ok());
        await save(page);
        // An account edit token refreshes saved editor values while preserving the dirty list.
        await refreshed;
        await expect(editor(stale)).toHaveValue('MODE Collector +s');
        const response = stale.waitForResponse(r => r.url() === url + '/server/edit');
        await save(stale);
        expect((await response).status()).toBe(409);
        await page.reload();
        await expect(editor(page)).toHaveValue(process.env.SUDA_COMMANDS_NEW);
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
