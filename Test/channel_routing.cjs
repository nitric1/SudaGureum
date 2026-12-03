const {openDetails} = require('./history_view.cjs');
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
        const channel = name => page.locator(':is(#channel-list, #workspace-catalog) a').filter({hasText: name});
        const messages = page.locator('#history-messages');
        await channel('#send').click();
        await page.locator('#draft').fill('draft in first channel');
        const bookmark = page.url();
        const servers = await context.newPage();
        await servers.goto(new URL('/servers', page.url()).href);
        const newName = 'Development & support';
        await servers.locator('form[action="/server/rename"]').getByLabel('Display name').fill(newName);
        await servers.getByRole('button', {name: 'Save name'}).click();
        await expect(servers.getByRole('heading', {name: newName, exact: true})).toBeVisible();
        await page.bringToFront();
        await expect(page.locator('.workspace-title')).toHaveText('#send');
        await expect(page.locator('.workspace-context')).toContainText(newName);
        await expect(page.locator('.workspace-composer > section > h3')).toHaveText('Send to #send on ' + newName);
        await expect(channel('#send')).toHaveAttribute('aria-label', newName + ' / #send');
        await expect(page.locator('#draft')).toHaveValue('draft in first channel');
        await servers.close();
        await page.goto(bookmark);
        await expect(page.locator('#draft')).toHaveValue('draft in first channel');
        await channel('#other').click();
        await expect(page.locator('#draft')).toHaveValue('');
        const otherPage = new URL(page.url());
        const id = otherPage.searchParams.get('conversation');
        await expect(id).toBe('9007199254740993');

        await page.getByRole('link', {name: 'Earlier messages', exact: true}).click();
        await expect(messages).toContainText('history #other');
        await expect(messages).not.toContainText('history #send');
        await openDetails(page);
        await page.getByRole('link', {name: 'Refresh to latest'}).click();
        await openDetails(page);
        await page.getByRole('link', {name: 'Messages before this interruption'}).first().click();
        await expect(messages.locator('tr[data-archive-id]').last()).toContainText('history #other');
        await openDetails(page);
        await page.getByRole('link', {name: 'Refresh to latest'}).click();
        await expect(new URL(page.url()).searchParams.get('conversation')).toBe(id);

        await page.locator('#draft').fill('from selected channel');
        await page.locator('#send').click();
        await expect(page.getByText('from selected channel', {exact: true}).and(messages.locator('pre'))).toHaveCount(1);
        await channel('#send').click();
        await expect(page.locator('#draft')).toHaveValue('draft in first channel');
        await expect(messages).not.toContainText('from selected channel');
        await channel('#left').click();
        await expect(messages).toContainText('history #left');
        await expect(page.locator('#send')).toBeDisabled();
        await channel('#other').click();
        const secondTab = await context.newPage();
        await secondTab.goto(otherPage.href);
        await secondTab.getByLabel('Account settings', {exact: true}).click();
        await secondTab.getByRole('button', {name: 'Sign out'}).click();
        await expect(page.locator('#send')).toBeDisabled({timeout: 15000});
        await page.goto('https://localhost:44444/channels');
        await expect(page.getByLabel('Password')).toBeVisible();
        console.log('PASS: Chrome live server rename, bookmarks, drafts, channel navigation, sends and cross-tab sign-out');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
