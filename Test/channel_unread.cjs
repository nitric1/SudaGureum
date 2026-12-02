const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket, lastFrame, replayFrame, holdSocketRequest, holdSocketFrame} = require('./hold_socket.cjs');

const expect = baseExpect.configure({timeout: 15000});
const replies = readline.createInterface({input: process.stdin});
const input = replies[Symbol.asyncIterator]();
const origin = 'https://localhost:44444';
const channel = process.env.SUDA_CHANNEL;
const baseline = process.env.SUDA_BASELINE;
const unread = page => page.locator('[data-unread-channel="' + channel + '"]');
const history = origin + '/history?conversation=' + channel;

async function fixture(command, ...args) {
    console.log(JSON.stringify([command, ...args]));
    const line = await input.next();
    assert.ok(!line.done, 'IRC fixture stopped');
    return JSON.parse(line.value);
}

// Use a disposable default context without Playwright's per-page focus override.
// Chrome then reports actual visible/hidden transitions when bringToFront switches tabs.
async function withBrowser(run) {
    const server = await chromium.launchServer({channel: process.argv[2],
        args: ['--remote-debugging-port=0', '--allow-insecure-localhost']});
    try {
        const prefix = '--user-data-dir=';
        const profile = server.process().spawnargs.find(arg => arg.startsWith(prefix)).slice(prefix.length);
        const port = fs.readFileSync(path.join(profile, 'DevToolsActivePort'), 'utf8').split('\n')[0].trim();
        const browser = await chromium.connectOverCDP('http://127.0.0.1:' + port, {noDefaults: true});
        const context = browser.contexts()[0];
        const page = await context.newPage();
        await page.goto(origin + '/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        await expect(page.locator('#composer')).toBeVisible();
        await run(context, page);
    } finally {
        await server.close();
    }
}

// Observe each DOM change so a later delivery cannot hide a temporary regression.
async function observeCount(page) {
    await unread(page).evaluate(node => {
        window.countObserver?.disconnect();
        window.countChanges = [];
        window.countObserver = new MutationObserver(() => window.countChanges.push(node.dataset.count));
        window.countObserver.observe(node, {attributes: true, attributeFilter: ['data-count']});
    });
}

async function run() {
    await withBrowser(async (context, page) => {
        let extraPolls = 0;
        page.on('request', req => { if (new URL(req.url()).pathname === '/unread') ++extraPolls; });
        await page.locator('#draft').fill('draft stays here');
        const list = await context.newPage();
        await list.goto(origin + '/channels');
        const newId = await fixture('join elsewhere');
        assert.equal(newId, '9007199254740993');
        for (const tab of [page, list]) {
            const row = tab.locator(':is(#channel-list, #workspace-catalog) li[data-channel-id="' + newId + '"]');
            await expect(row.locator('a')).toContainText('#new-channel');
            await expect(row.locator('[data-unread-channel]')).toHaveAttribute('data-count', '1');
        }
        await page.bringToFront();
        await expect(page.locator('#draft')).toHaveValue('draft stays here');
        await fixture('messages', 'first', 'second', 'third');
        await fixture('topic');
        await expect(unread(page)).toHaveAttribute('data-count', '3');
        assert.equal(extraPolls, 0, 'History polled counts separately from its normal updates');
        await page.goto(origin + '/channels');
        await expect(unread(page)).toHaveAttribute('data-count', '3');
    });
    await fixture('messages', 'while browser closed');

    await withBrowser(async (context, list) => {
        await list.goto(origin + '/channels');
        await expect(unread(list)).toHaveAttribute('data-count', '4');
        const help = await context.newPage();
        await watchSocket(help);
        await help.goto(history + '&before=' + baseline);
        const passage = await help.locator('tbody tr').first().textContent();
        const fifth = await fixture('messages', 'fifth, on an older page');
        await expect(help.locator('#new-messages')).toBeVisible();
        await expect(unread(help)).toHaveAttribute('data-count', '5');
        assert.equal(await help.locator('tbody tr').first().textContent(), passage);
        assert.equal(await fixture('progress'), baseline);

        await list.bringToFront();
        await expect.poll(() => help.evaluate(() => document.visibilityState)).toBe('hidden');
        await help.goto(history);
        await expect(help.locator('tbody tr').last()).toContainText('fifth, on an older page');
        await readySocket(help);
        await readySocket(help, 'account.open');
        assert.equal(await help.evaluate(() => document.visibilityState), 'hidden');
        assert.equal(await fixture('progress'), baseline);
        await expect(unread(list)).toHaveAttribute('data-count', '5');

        // A peer arrives after the displayed boundary but before the server receives this command.
        const command = await holdSocketRequest(help, 'conversation.read');
        const acknowledged = await holdSocketFrame(help, 'conversation.read');
        await help.bringToFront();
        try {
            assert.equal((await command.ready()).params.displayed, fifth);
            const sixth = await fixture('messages', 'after the rendered boundary');
            await command.release();
            await acknowledged.ready();
            const result = (await lastFrame(help, 'conversation.read')).data;
            assert.equal(result.read_position, fifth);
            assert.equal(result.unread, '1');
            await acknowledged.release();
            await expect.poll(() => fixture('progress')).toBe(sixth);

            await help.evaluate(() => document.getElementById('history-log').scrollTo(0, 0));
            await expect.poll(() => help.evaluate(() => document.getElementById('history-log').scrollTop)).toBe(0);
            const seventh = await fixture('messages', 'while reading above the live edge');
            await expect(help.locator('#new-messages')).toBeVisible();
            assert.equal(await fixture('progress'), sixth);
            await expect(unread(help)).toHaveAttribute('data-count', '1');
            const oldAccount = await lastFrame(help, 'account.batch');
            await help.evaluate(() => { window.socketProbe.errors['conversation.read'] = ['unavailable']; });
            await help.locator('#new-messages').click();
            await expect.poll(() => fixture('progress')).toBe(seventh);
            await expect(unread(help)).toHaveAttribute('data-count', '0');
            await observeCount(help);
            await replayFrame(help, oldAccount);
            await expect(unread(help)).toHaveAttribute('data-count', '0');
            assert.ok(!(await help.evaluate(() => window.countChanges)).includes('1'), 'Stale account batch restored a read count');

            const oldAck = await holdSocketFrame(help, 'conversation.read');
            let ninth;
            try {
                await fixture('messages', 'eighth, displayed before scroll');
                await oldAck.ready();
                await help.evaluate(() => document.getElementById('history-log').scrollTo(0, 0));
                await expect.poll(() => help.evaluate(() => document.getElementById('history-log').scrollTop)).toBe(0);
                ninth = await fixture('messages', 'ninth, after the saved acknowledgement');
                await expect(unread(help)).toHaveAttribute('data-count', '1');
                await expect(help.locator('#new-messages')).toBeVisible();
                await observeCount(help);
            } finally {
                await oldAck.release();
            }
            await help.evaluate(() => new Promise(requestAnimationFrame));
            assert.ok(!(await help.evaluate(() => window.countChanges)).includes('0'), 'Delayed ACK erased a new unread count');
            await expect(unread(list)).toHaveAttribute('data-count', '1');
            await help.locator('#new-messages').click();
            await expect.poll(() => fixture('progress')).toBe(ninth);
            await expect(unread(help)).toHaveAttribute('data-count', '0');
        } finally {
            await command.release();
        }
        await expect(unread(list)).toHaveAttribute('data-count', '0');
    });
}

run().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => replies.close());
