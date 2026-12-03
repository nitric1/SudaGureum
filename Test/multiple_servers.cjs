const assert = require('node:assert/strict');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {randomUUID} = require('node:crypto');
const {watchSocket, readySocket, holdSocketFrame} = require('./hold_socket.cjs');

async function run() {
    const [channel, first, second, server, replacementPort] = process.argv.slice(2);
    const origin = 'https://localhost:44444';
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const page = await context.newPage();
        await watchSocket(page);
        const [name, value] = process.env.SUDA_TEST_SESSION.split('=');
        await context.addCookies([{name, value, url: origin, secure: true, httpOnly: true}]);
        await page.goto(origin + '/servers');
        const listTab = await context.newPage();
        await watchSocket(listTab);
        await listTab.goto(page.url());
        await readySocket(listTab, 'account.open');
        // Time out one request, exhaust two server failures, then recover explicitly on a quiet profile.
        let failedEditorReads = 0;
        await listTab.route('**/unread?settings=1**', route => {
            if (++failedEditorReads === 1) return;
            return route.fulfill({status: 503, body: '{}'});
        }, {times: 3});
        const add = page.locator('form[action="/server/add"]');
        await add.locator('[name="display_name"]').fill('Browser profile');
        await add.locator('[name="host"]').fill('localhost');
        await add.locator('[name="port"]').fill('6667');
        await add.locator('[name="nickname"]').fill('BrowserNick');
        await add.getByRole('button').click();
        const retrySettings = listTab.getByRole('button', {name: 'Retry saved settings', exact: true});
        await expect(retrySettings).toBeVisible({timeout: 25000});
        await listTab.waitForTimeout(3500);
        expect(failedEditorReads).toBe(3);
        await retrySettings.click();
        const added = listTab.locator('#server-list > li').filter({has: listTab.getByRole('heading', {name: 'Browser profile'})});
        await expect(added.getByRole('button', {name: 'Connect', exact: true})).toBeVisible({timeout: 12000});
        await expect(added.locator('form[action="/join"] [name="server"]')).toHaveValue(await added.getAttribute('data-server-key'));
        const settings = added.locator('form[action="/server/edit"]');
        await settings.locator('[name="nickname"]').fill('EditedNick');
        const key = await added.getAttribute('data-server-key');
        const otherEditor = page.locator('li[data-server-key="' + key + '"] form[action="/server/edit"]');
        // Let HTTPS see a newer edit before its account token reaches this tab.
        let releaseSettings, settingsRequested;
        const settingsGate = new Promise(resolve => { releaseSettings = resolve; });
        const requestedSettings = new Promise(resolve => { settingsRequested = resolve; });
        let settingsReads = 0;
        const delaySettings = async route => {
            if (++settingsReads === 1) { settingsRequested(); await settingsGate; }
            await route.continue();
        };
        await listTab.route('**/unread?settings=1**', delaySettings);
        let lateEdit;
        try {
            await otherEditor.locator('[name="port"]').fill('6668');
            await otherEditor.getByRole('button').click();
            await requestedSettings;
            lateEdit = await holdSocketFrame(listTab, 'account.batch');
            await otherEditor.locator('[name="port"]').fill('6669');
            await otherEditor.getByRole('button').click();
            await lateEdit.ready();
            const fetched = listTab.waitForResponse(response => response.url().includes('/unread?settings=1'));
            releaseSettings(); await fetched;
            await listTab.waitForTimeout(3500);
            expect(settingsReads).toBe(1);
            await lateEdit.release(); lateEdit = null;
            await expect(settings.locator('[name="port"]')).toHaveValue('6669');
            expect(settingsReads).toBe(2);
        } finally {
            releaseSettings(); if (lateEdit) await lateEdit.release();
            await listTab.unroute('**/unread?settings=1**', delaySettings);
        }
        await otherEditor.locator('[name="port"]').fill('6699');
        await otherEditor.locator('[name="tls"]').uncheck();
        await otherEditor.getByRole('button').click();
        await expect(settings.locator('[name="port"]')).toHaveValue('6699', {timeout: 10000});
        await expect(settings.locator('[name="tls"]')).not.toBeChecked();
        await expect(added.locator('[data-endpoint]')).toHaveText('localhost:6699 (plain TCP)');
        await expect(settings.locator('[name="nickname"]')).toHaveValue('EditedNick');
        await settings.getByRole('button').click();
        await expect(settings.locator('[name="port"]')).toHaveValue('6699');
        await expect(settings.locator('[name="nickname"]')).toHaveValue('EditedNick');
        await listTab.reload();
        await expect(settings.locator('[name="nickname"]')).toHaveValue('EditedNick');
        await expect(settings.locator('[name="port"]')).toHaveValue('6699');
        await expect(settings.locator('[name="tls"]')).not.toBeChecked();
        await page.goto(origin + '/history?conversation=' + first);
        const select = id => page.locator(':is(#channel-list, #workspace-catalog) a[href="/history?conversation=' + id + '"]').click();
        const history = page.locator('#history-messages tbody:not(#history-attempts)');
        await expect(page.locator('[data-catalog-server]')).toHaveCount(3);
        await expect(page.locator('[aria-current="page"]')).toHaveAttribute('href', '/history?conversation=' + first);
        await page.locator('#draft').fill('draft for A');
        await select(second);
        const bookmark = page.url();
        await expect(page.locator('#draft')).toHaveValue('');
        await expect(history).toContainText('only on B');
        await page.locator('#draft').fill('browser send on B');
        await readySocket(page);
        const heldSend = await holdSocketFrame(page, 'submission.send');
        await page.locator('#send').click();
        await heldSend.ready();
        const submission = await page.evaluate(() => window.socketProbe.latest['submission.send'].data);
        try {
            await select(first);
            await expect(page.locator('#draft')).toHaveValue('draft for A');
        } finally {
            await heldSend.release();
        }
        await expect(page.locator('#history-log')).not.toContainText('browser send on B');
        await select(second);
        await expect(history).toContainText('browser send on B');
        const outcome = async () => (await context.request.get(origin + '/submission?conversation=' + second + '&id=' + submission.id)).json();
        const readPosition = async () => {
            const response = await context.request.get(origin + '/unread');
            return (await response.json()).conversations.find(row => row.conversation === second).read_position;
        };
        await expect.poll(async () => (await outcome()).state).toBe('sent');
        const archiveId = (await outcome()).archive_id;
        expect(archiveId).toMatch(/^[1-9][0-9]*$/);
        await expect.poll(readPosition).toBe(archiveId);
        await select(first);
        const pendingJoin = page.locator('[data-catalog-server="' + server + '"] .catalog-join');
        await pendingJoin.locator('summary').click();
        await pendingJoin.locator('input[name="name"]').fill('#unsubmitted-channel');
        await pendingJoin.locator('input[name="key"]').fill('unsubmitted-key');
        await pendingJoin.locator('form').evaluate(form => { window.savedJoinForm = form; });
        const profile = listTab.locator('li[data-server-key="' + server + '"]');
        const rename = profile.locator('form[action="/server/rename"]');
        await rename.locator('[name="display_name"]').fill('Renamed B');
        await rename.getByRole('button').click();
        const endpoint = profile.locator('form[action="/server/edit"]');
        await endpoint.locator('[name="host"]').fill('localhost');
        await endpoint.locator('[name="port"]').fill(replacementPort);
        await endpoint.getByRole('button').click();
        await profile.getByRole('button', {name: 'Stop', exact: true}).click();
        await profile.getByRole('button', {name: 'Connect', exact: true}).click();
        await expect(profile.locator('[data-connection-status]')).toHaveText('Connected', {timeout: 10000});
        await expect(page.locator('#draft')).toHaveValue('draft for A');
        expect(await readPosition()).toBe(archiveId);
        await expect(pendingJoin.locator('input[name="name"]')).toHaveValue('#unsubmitted-channel');
        await expect(pendingJoin.locator('input[name="key"]')).toHaveValue('unsubmitted-key');
        assert.ok(await pendingJoin.locator('form').evaluate(form => form === window.savedJoinForm));
        await expect(page.locator('[aria-current="page"]')).toHaveAttribute('href', '/history?conversation=' + first);
        await page.goto(bookmark);
        await expect(page.locator('.workspace-title')).toHaveText('#dev');
        await expect(page.locator('.workspace-context')).toContainText('Renamed B');
        await expect(history).toContainText('browser send on B');
        await expect(history).not.toContainText('only on A');
        expect(await outcome()).toMatchObject({state: 'sent', archive_id: archiveId});

        const token = await page.locator('input[name="csrf"]').first().inputValue();
        await listTab.locator('form[action="/logout"] button').click();
        // Replay the cookie and token the still-open reader possessed at sign-out.
        const headers = {Cookie: name + '=' + value};
        for (const url of [origin + '/servers', bookmark, origin + '/mentions']) {
            const denied = await page.request.get(url, {headers, maxRedirects: 0});
            expect(denied.status()).toBe(303);
            expect(denied.headers().location).toBe('/login');
        }
        for (const path of ['/unread', '/mentions/updates', '/submission?conversation=' + second + '&id=' + submission.id]) {
            expect((await page.request.get(origin + path, {headers})).status()).toBe(401);
        }
        const settingsFields = {host: 'localhost', port: replacementPort, nickname: 'OtherNick'};
        for (const [path, fields] of [
            ['/server/add', {...settingsFields, display_name: 'New profile'}],
            ['/server/edit', {...settingsFields, server}], ['/server/rename', {server, display_name: 'New name'}],
            ['/server/connect', {server}], ['/server/stop', {server}],
            ['/join', {server, name: '#other'}], ['/part', {channel: second}],
            ['/send', {conversation: second, id: randomUUID().replaceAll('-', ''), text: 'signed-out send'}],
            ['/read', {conversation: second, displayed: archiveId}],
        ]) {
            const denied = await page.request.post(origin + path, {headers, form: {csrf: token, ...fields}, maxRedirects: 0});
            expect(denied.status(), path).toBe(401);
        }
        await page.goto(bookmark);
        await expect(page.getByRole('button', {name: 'Sign in'})).toBeVisible();
        console.log('PASS: two tabs preserve drafts, send outcome and bookmark across a profile edit and revoke session access on logout');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
