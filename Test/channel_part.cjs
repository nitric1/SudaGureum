const assert = require('node:assert/strict');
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
        await page.locator(':is(#channel-list, #workspace-catalog) a').filter({hasText: '#private'}).click();
        const original = page.url();
        const history = page.locator('#history-messages tbody:not(#history-attempts)');
        const draft = page.locator('#draft'), leave = page.locator('#leave-channel'), status = page.locator('#send-status');
        await expect(page.locator('#send')).toBeEnabled();
        const oldRevision = await leave.getAttribute('data-membership-revision');
        assert.ok(oldRevision);

        const stale = await context.newPage();
        // Hold this tab at its last HTTPS observation while another tab replaces the key.
        await stale.routeWebSocket('**/ws', socket => socket.close());
        await stale.goto(original);
        await expect(stale.locator('#leave-channel')).toHaveAttribute('data-membership-revision', oldRevision);
        let partRequests = 0;
        context.on('request', request => {
            if (new URL(request.url()).pathname === '/part') ++partRequests;
        });
        await draft.fill('/part #other');
        await page.locator('#send').click();
        await expect(status).toHaveText('Use /part without arguments.');
        assert.equal(partRequests, 0);
        await page.locator('#draft').fill('before departure');
        await page.locator('#send').click();
        await expect(history).toContainText('before departure');
        let releaseReply;
        const replyHeld = new Promise(resolve => { releaseReply = resolve; });
        await page.route('**/part', async route => {
            const response = await route.fetch({maxRedirects: 0});
            await replyHeld;
            await route.fulfill({response});
        }, {times: 1});
        const post = page.waitForRequest('**/part');
        await draft.fill('/PART');
        await expect(page.locator('#send')).toBeEnabled();
        await draft.press('Enter');
        const fields = new URLSearchParams((await post).postData());
        assert.equal(fields.get('mode'), 'composer');
        assert.equal(fields.get('membership_revision'), oldRevision);
        assert.equal(fields.get('channel'), new URL(original).searchParams.get('conversation'));
        await draft.fill('newer private draft');
        releaseReply();
        await expect(status).toHaveText('Channel departure saved.');
        await expect(draft).toHaveValue('newer private draft');
        await expect(page.locator('#membership-status')).toContainText('Leaving');
        await expect(page.locator('#send')).toBeDisabled();
        console.log('confirm PART');
        const warningRejoin = page.locator('#composer-notices').getByRole('button', {name: 'Rejoin channel', exact: true});
        await expect(warningRejoin).toBeVisible({timeout: 10000});
        await expect(leave).not.toHaveAttribute('data-membership-revision', oldRevision);
        await draft.fill('/part');
        await page.locator('#send').click();
        await expect(status).toHaveText('There is no current channel membership to leave.');
        assert.equal(partRequests, 1);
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
        await expect(leave).not.toHaveAttribute('data-membership-revision', oldRevision);
        await stale.locator('#draft').fill('/part');
        const stalePost = stale.waitForResponse('**/part');
        await stale.locator('#send').click();
        const staleReply = await stalePost;
        assert.equal(staleReply.status(), 409);
        assert.equal(new URLSearchParams(staleReply.request().postData()).get('membership_revision'), oldRevision);
        await expect(stale.locator('#send-status')).toContainText('The saved channel membership has changed.');
        await expect(stale.locator('#draft')).toHaveValue('/part');
        await expect(page.locator('#membership-status')).toContainText('Joined');
        await page.locator('#draft').fill('after return');
        await page.locator('#send').click();
        await expect(history).toContainText('after return');
        await expect(history).toContainText('before departure');

        const peer = await context.newPage();
        await peer.goto(original);
        await peer.locator('#draft').fill('/query Peer');
        await expect(peer.locator('#send')).toBeEnabled();
        await peer.locator('#draft').press('Enter');
        await expect(peer.locator('#composer')).toHaveAttribute('data-kind', 'peer');
        await peer.locator('#draft').fill('/part');
        await peer.locator('#send').click();
        await expect(peer.locator('#send-status')).toHaveText('Use /part in a channel view.');
        assert.equal(partRequests, 2);

        await expect(page.locator('#send')).toBeEnabled();
        const currentRevision = await leave.getAttribute('data-membership-revision');
        console.log('stop IRC');
        await expect(page.locator('#membership-status')).toContainText('Server stopped');
        await expect(leave).toHaveAttribute('data-membership-revision', currentRevision);
        await draft.fill('/part');
        await draft.press('Enter');
        await expect(status).toHaveText('Channel departure saved.');
        await expect(draft).toHaveValue('');
        await expect(page.locator('#membership-status')).toContainText('Archived');
        assert.equal(partRequests, 3);
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
