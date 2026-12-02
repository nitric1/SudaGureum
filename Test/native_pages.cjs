const assert = require('node:assert/strict');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');

const origin = 'https://localhost:44444';

async function run() {
    const browser = await chromium.launch({channel: process.argv[2]});
    try {
        for (const [javaScriptEnabled, width] of [[false, 1280], [false, 390], [true, 390]]) {
            const context = await browser.newContext({ignoreHTTPSErrors: true, javaScriptEnabled, viewport: {width, height: 844}});
            const page = await context.newPage();
            const errors = [], styles = [];
            page.on('pageerror', error => errors.push(error.message));
            page.on('request', request => { if (request.resourceType() === 'stylesheet') styles.push(request.url()); });
            await page.goto(origin + '/login');
            const user = page.getByLabel('User ID'), password = page.getByLabel('Password', {exact: true});
            // The native required constraint must prevent an empty submission.
            await user.focus();
            await user.press('Enter');
            await expect(page).toHaveURL(origin + '/login');
            await expect(user).toBeFocused();
            await user.fill(process.env.SUDA_TEST_USER);
            await page.keyboard.press('Tab');
            await expect(password).toBeFocused();
            await page.keyboard.type('incorrect');
            await page.keyboard.press('Tab');
            await expect(page.getByRole('button', {name: 'Sign in'})).toBeFocused();
            await page.keyboard.press('Enter');
            await expect(page.getByRole('alert')).toHaveText('Incorrect user ID or password.');
            await user.fill(process.env.SUDA_TEST_USER);
            await password.fill(process.env.SUDA_TEST_PASSWORD);
            await password.press('Enter');
            await expect(page).toHaveURL(origin + '/');
            await page.goto(origin + '/channels');

            for (const [label, path] of [['Servers', '/servers'], ['Unread channels', '/unread-channels'],
                                          ['Unread mentions', '/mentions'], ['Channels', '/channels']]) {
                const link = page.getByRole('navigation', {name: 'Account navigation'}).getByRole('link', {name: label, exact: true});
                await link.focus();
                await link.press('Enter');
                await expect(page).toHaveURL(origin + path);
                await expect(page.getByRole('main')).toHaveCount(1);
                await expect(page.locator('footer[aria-label="Account"]')).toContainText('Account: ' + process.env.SUDA_TEST_USER);
            }
            await page.getByRole('link', {name: 'Servers', exact: true}).press('Enter');
            const server = page.locator('#server-list > li').first();
            await expect(server.getByRole('group', {name: 'Connection controls', exact: true})).toBeVisible();
            const rename = server.locator('form[action="/server/rename"]');
            await rename.getByLabel('Display name').fill('Native <network>');
            await rename.getByLabel('Display name').press('Tab');
            await expect(rename.getByRole('button', {name: 'Save name'})).toBeFocused();
            await page.keyboard.press('Enter');
            await expect(server.getByRole('heading', {name: 'Native <network>', exact: true})).toBeVisible();
            const edit = server.locator('form[action="/server/edit"]');
            await expect(edit.getByLabel('Server password', {exact: true})).toHaveValue('');
            await expect(edit.getByLabel('NickServ password', {exact: true})).toHaveValue('');
            const save = edit.getByRole('button', {name: 'Save connection settings'});
            await save.focus();
            await save.press('Enter');
            await expect(page).toHaveURL(origin + '/servers');
            await page.getByRole('navigation', {name: 'Account navigation'}).getByRole('link', {name: 'Channels', exact: true}).press('Enter');
            const join = page.locator('#server-joins form');
            await join.getByLabel('Channel', {exact: true}).fill('#keyboard');
            await join.getByLabel('Channel', {exact: true}).press('Tab');
            await expect(join.getByLabel('Channel key (optional)')).toBeFocused();
            await page.keyboard.press('Tab');
            await expect(join.getByRole('button', {name: 'Join', exact: true})).toBeFocused();
            await page.keyboard.press('Enter');
            await expect(page).toHaveURL(/\/history\?conversation=\d+$/);
            await expect(page.locator('.workspace-title')).toHaveText('#keyboard');
            await expect(page.locator('.workspace-context')).toContainText('Native <network>');
            await page.goto(origin + '/channels');
            if (javaScriptEnabled) {
                await expect(page.locator('#notification-toggle')).toBeEnabled();
                await expect(page.locator('#web-status')).toHaveText('Live updates are connected.');
            }
            // Return to a native page before checking its resource policy.
            styles.length = 0;
            await page.goto(origin + '/mentions');
            await expect(page.locator('#mentions-empty')).toBeVisible();
            assert.deepEqual(styles, []);
            await page.screenshot({path: require('node:path').join(process.env.TEMP, `native-${javaScriptEnabled}-${width}.png`), fullPage: true});
            await page.getByRole('button', {name: 'Sign out'}).focus();
            await page.keyboard.press('Enter');
            await expect(page).toHaveURL(origin + '/login');
            await page.goto(origin + '/servers');
            await expect(page).toHaveURL(origin + '/login');
            assert.deepEqual(errors, []);
            await context.close();
            console.log(`PASS: keyboard login, navigation, profile edits, join and sign-out; JS=${javaScriptEnabled}, width=${width}`);
        }
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
