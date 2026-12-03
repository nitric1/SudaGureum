const {openDetails} = require('./history_view.cjs');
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
        await page.locator(':is(#channel-list, #workspace-catalog) a').filter({hasText: '#private'}).click();
        const original = page.url();
        const history = page.locator('#history-messages tbody:not(#history-attempts)');
        await page.locator('#draft').fill('before departure');
        await page.locator('#send').click();
        await expect(history).toContainText('before departure');
        await openDetails(page);
        await page.getByRole('button', {name: /^Leave( channel)?$/i}).click();
        await expect(page.locator('#membership-status')).toContainText('Leaving');
        await expect(page.locator('#send')).toBeDisabled();
        console.log('confirm PART');
        const warningRejoin = page.locator('#composer-notices').getByRole('button', {name: 'Rejoin channel', exact: true});
        await expect(warningRejoin).toBeVisible({timeout: 10000});
        await warningRejoin.click();
        await expect(history).toContainText('before departure');
        const form = page.locator('#rejoin-channel');
        const button = form.getByRole('button', {name: 'Rejoin', exact: true});
        await expect(form.locator('[name="key"]')).toHaveValue('');
        await form.locator('[name="key"]').fill(process.env.SUDA_NEW_KEY);
        await button.click();
        await expect(page.locator('#membership-status')).toContainText('Joining');
        await expect(page.locator('#send')).toBeDisabled();
        console.log('confirm JOIN');
        await expect(page.locator('#send')).toBeEnabled({timeout: 10000});
        await expect(page).toHaveURL(original);
        await page.locator('#draft').fill('after return');
        await page.locator('#send').click();
        await expect(history).toContainText('after return');
        await expect(history).toContainText('before departure');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
