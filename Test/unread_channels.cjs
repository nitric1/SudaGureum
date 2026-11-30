const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {holdResponse} = require('./hold_response.cjs');
const {readySocket, lastFrame, replayFrame} = require('./hold_socket.cjs');
const {watchLiveView} = require('./live_view.cjs');

const expect = baseExpect.configure({timeout: 15000});
const replies = readline.createInterface({input: process.stdin});
const input = replies[Symbol.asyncIterator]();
const origin = 'https://localhost:44444';

async function fixture(command) {
    console.log(command);
    const reply = await input.next();
    assert.equal(reply.value, 'ok', 'IRC fixture did not complete ' + command);
}

async function watchRows(list, channel) {
    await list.evaluate(id => {
        window.rowObserver?.disconnect();
        window.rowChanges = [];
        window.rowObserver = new MutationObserver(records => {
            for (const record of records) {
                for (const node of record.addedNodes)
                    if (node.dataset?.channelId === id) window.rowChanges.push('added');
                for (const node of record.removedNodes)
                    if (node.dataset?.channelId === id) window.rowChanges.push('removed');
            }
        });
        window.rowObserver.observe(document.getElementById('unread-list'), {childList: true});
    }, channel);
}

async function liveChanges(list, row, first, second) {
    await fixture('reconnect B');
    await fixture('first after reconnect');
    await expect(row(second).locator('[data-count]')).toHaveAttribute('data-count', '1');
    await expect(row(second).getByRole('link')).toHaveText('Network B / #dev');
    await row(second).getByRole('link').focus();
    await fixture('rename B');
    await expect(row(second).getByRole('link')).toHaveText('B & <friends> / #dev');
    await expect(row(second).getByRole('link')).toBeFocused();
    const reader = await list.context().newPage();
    const oldSnapshot = await lastFrame(list, 'account.open');
    try {
        await reader.goto(origin + '/history?channel=' + second);
        await reader.evaluate(() => window.scrollTo(0, document.documentElement.scrollHeight));
        await expect(row(second)).toHaveCount(0);
        await watchRows(list, second);
    } finally {
        await replayFrame(list, {type: 'event', event: 'account.batch', data: oldSnapshot.data});
    }
    assert.ok(!(await list.evaluate(() => window.rowChanges)).includes('added'), 'Delayed account snapshot restored a cleared channel');

    const oldRead = await holdResponse(reader, '/read');
    await fixture('message acknowledged by delayed response');
    await oldRead.ready();
    let allowRead;
    const gate = new Promise(resolve => { allowRead = resolve; });
    await reader.route('**/read', async route => { await gate; await route.continue(); }, {times: 1});
    try {
        await fixture('message newer than acknowledgement');
        await expect(row(second).locator('[data-count]')).toHaveAttribute('data-count', '1');
        await watchRows(list, second);
        await reader.evaluate(() => { window.lateReadApplied = new Promise(resolve => document.addEventListener('sudagureum:unread', resolve, {once: true})); });
        await oldRead.release();
        await reader.evaluate(() => window.lateReadApplied);
        assert.ok(!(await list.evaluate(() => window.rowChanges)).includes('removed'), 'Delayed read cleared a newer message');
        await expect(row(first).locator('[data-count]')).toHaveAttribute('data-count', '2');
    } finally {
        allowRead();
    }
    await expect(row(second)).toHaveCount(0);
    await reader.goto(origin + '/history?channel=' + first);
    await reader.evaluate(() => window.scrollTo(0, document.documentElement.scrollHeight));
    await expect(list.locator('#unread-list li')).toHaveCount(0);
    await expect(list.locator('#unread-empty')).toBeVisible();
    console.error('PASS: two tabs, returning unread channels, delayed account snapshot and delayed acknowledgement');
}

async function run() {
    const [browserChannel, name, first, second, latest] = process.argv.slice(2);
    const browser = await chromium.launch({channel: browserChannel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true, viewport: {width: 1200, height: 1400}});
        const page = await context.newPage();
        const quiet = await watchLiveView(page);
        await page.goto(origin + '/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        await page.getByRole('link', {name: 'Unread channels', exact: true}).click();
        await quiet();
        const row = id => page.locator('#unread-list [data-channel-id="' + id + '"]');
        await expect(row(first).getByRole('link')).toHaveText(name + ' / #dev');
        await expect(row(second).getByRole('link')).toHaveText('Network B / #dev');
        await expect(row(first).locator('[data-count]')).toHaveAttribute('data-count', '2');
        await expect(row(second).locator('[data-count]')).toHaveAttribute('data-count', '3');
        const observer = await context.newPage();
        await observer.goto(page.url());
        const observed = id => observer.locator('#unread-list [data-channel-id="' + id + '"]');
        await expect(observed(second)).toContainText('Unread: 3');
        await fixture('stop B');
        await page.bringToFront();
        const history = await row(second).getByRole('link').getAttribute('href');
        await page.goto(origin + history + '&before=' + latest);
        await expect(page.locator('tbody')).toContainText('first on B');
        await readySocket(page);
        await page.getByRole('link', {name: 'Unread channels', exact: true}).click();
        await expect(row(second).locator('[data-count]')).toHaveAttribute('data-count', '3');
        await row(second).getByRole('link').click();
        await expect(page.locator('tbody')).toContainText('third on B');
        await page.evaluate(() => window.scrollTo(0, document.documentElement.scrollHeight));
        await expect(page.locator('[data-unread-channel="' + second + '"]')).toHaveAttribute('data-count', '0', {timeout: 12000});
        await page.getByRole('link', {name: 'Unread channels', exact: true}).click();
        await expect(row(second)).toHaveCount(0);
        await expect(row(first).locator('[data-count]')).toHaveAttribute('data-count', '2');
        await expect(observed(second)).toHaveCount(0);
        await expect(observed(first)).toContainText('Unread: 2');
        await observer.close();
        console.error('PASS: earlier history preserves unread progress and the live end clears only the stopped conversation');
        await liveChanges(page, row, first, second);
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => replies.close());
