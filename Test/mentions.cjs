const {openDetails} = require('./history_view.cjs');
const assert = require('node:assert/strict');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket, lastFrame, replayFrame, holdSocketFrame} = require('./hold_socket.cjs');
const {watchLiveView} = require('./live_view.cjs');

async function run() {
    const [browserChannel, first, second, target, renamed, bMention] = process.argv.slice(2);
    const origin = 'https://localhost:44444';
    const browser = await chromium.launch({channel: browserChannel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const list = await context.newPage();
        const quiet = await watchLiveView(list);
        await list.goto(origin + '/mentions');
        await list.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await list.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await list.getByRole('button', {name: 'Sign in'}).click();
        await list.getByRole('link', {name: 'Unread mentions', exact: true}).click();
        await quiet();
        console.log('ready for live mention');
        await expect(list.locator('#mention-list li').first()).toContainText('Collector: live after restart');
        const reader = await context.newPage();
        await watchSocket(reader);
        async function openMention(channel, id, text) {
            const entry = reader.locator('li[data-message-id="' + id + '"]');
            await expect(entry).toHaveAttribute('data-channel-id', channel);
            await entry.getByRole('link').click();
            await expect(reader).toHaveURL(origin + '/history?conversation=' + channel + '&message=' + id + '#message-' + id);
            await expect(reader.locator('tr:target')).toHaveAttribute('id', 'message-' + id);
            await expect(reader.locator('tr:target')).toContainText(text);
        }
        await reader.goto(list.url());
        await openMention(second, bMention, 'OtherNick: keep on B');
        await expect(reader.locator('#membership-status')).toHaveText('Server stopped');
        await reader.goto(list.url());
        await reader.getByRole('link', {name: 'Older mentions'}).click();
        await openMention(first, renamed, 'hello, new{nick}!');
        await reader.goto(list.url());
        await reader.getByRole('link', {name: 'Older mentions'}).click();
        await openMention(first, target, 'COLLECTOR: <old & offline>');
        await expect(reader.locator('tr:target')).toBeInViewport();
        await expect(reader.locator('tbody')).toContainText('context before');
        await expect(reader.locator('tbody')).toContainText('context after');
        await readySocket(reader);
        const rows = list.locator('#mention-list li');
        await expect(rows).toHaveCount(50);
        const oldSnapshot = await lastFrame(list, 'account.open');
        const olderPage = await context.newPage(), errors = [];
        olderPage.on('pageerror', error => errors.push(error.message));
        await watchSocket(olderPage);
        await olderPage.goto(origin + '/mentions?before=' + bMention);
        await readySocket(olderPage, 'account.open');
        await expect(olderPage.locator('#mention-list li')).toHaveCount(50);
        await expect(olderPage.locator('#older-mentions')).toBeVisible();
        const clearedOlderPage = await holdSocketFrame(olderPage, 'account.batch');
        try {
            await openDetails(reader);
            await reader.getByRole('link', {name: 'Refresh to latest'}).click();
            await reader.evaluate(() => document.getElementById('history-log').scrollTo(0, document.getElementById('history-log').scrollHeight));
            await expect(list.locator('[data-channel-id="' + first + '"]')).toHaveCount(0);
            await clearedOlderPage.ready();
            await expect(olderPage.locator('#mention-list li')).toHaveCount(0);
            await expect(olderPage.locator('#older-mentions')).toBeHidden();
            assert.deepEqual(errors, [], 'A cross-tab read broke an emptied older mention page');
            await list.evaluate(id => {
                window.restored = false;
                new MutationObserver(records => {
                    for (const record of records)
                        for (const node of record.addedNodes)
                            if (node.dataset?.channelId === id) window.restored = true;
                }).observe(document.getElementById('mention-list'), {childList: true});
            }, first);
        } finally {
            await replayFrame(list, {type: 'event', event: 'account.batch', data: oldSnapshot.data});
            await clearedOlderPage.release(); await olderPage.close();
        }
        await expect(rows).toHaveCount(1);
        await expect(rows.first()).toHaveAttribute('data-channel-id', second);
        await expect(rows.first()).toContainText('Network B / #dev');
        await expect(list.getByRole('link', {name: 'Older mentions'})).toHaveCount(0);
        assert.equal(await list.evaluate(() => window.restored), false, 'Stale snapshot restored a read mention');
        console.log('PASS: paged mention link, anchored passage, and isolated cross-tab clearing with a delayed snapshot');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
