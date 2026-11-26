const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');

const expect = baseExpect.configure({timeout: 15000});
const replies = readline.createInterface({input: process.stdin});
const input = replies[Symbol.asyncIterator]();
const origin = 'https://localhost:44444';
const channel = process.env.SUDA_CHANNEL;
const baseline = process.env.SUDA_BASELINE;
const unread = page => page.locator('[data-unread-channel="' + channel + '"]');
const history = origin + '/history?channel=' + channel;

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

async function holdResponse(page, pathname) {
    await page.evaluate(path => {
        const original = window.fetch;
        window.capturedResponse = false;
        const hold = new Promise(resolve => { window.releaseResponse = resolve; });
        window.fetch = async (...args) => {
            if (new URL(args[0], location.href).pathname !== path) return original(...args);
            window.fetch = original;
            const response = await original(...args);
            window.capturedResponse = true;
            await hold;
            return response;
        };
    }, pathname);
    return {
        ready: () => expect.poll(() => page.evaluate(() => window.capturedResponse)).toBe(true),
        release: () => page.evaluate(() => window.releaseResponse())
    };
}

// Polling can correct an old value again. Observe each DOM change to catch a temporary regression.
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
            const row = tab.locator('#channel-list li[data-channel-id="' + newId + '"]');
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
        await help.waitForResponse(r => r.url().includes('/updates?'));
        assert.equal(await help.evaluate(() => document.visibilityState), 'hidden');
        assert.equal(await fixture('progress'), baseline);
        await expect(unread(list)).toHaveAttribute('data-count', '5');

        // Hold the first real read POST. A peer arrives after the rendered boundary.
        let pending, release;
        const hold = new Promise(resolve => { release = resolve; });
        await help.route('**/read', async route => {
            pending = new URLSearchParams(route.request().postData()).get('displayed');
            await hold;
            await route.continue();
        }, {times: 1});
        await help.bringToFront();
        try {
            await expect.poll(() => pending).toBe(fifth);
            const sixth = await fixture('messages', 'after the rendered boundary');
            const acknowledged = help.waitForResponse(r => r.url() === origin + '/read');
            release();
            const result = await (await acknowledged).json();
            assert.equal(result.read_position, fifth);
            assert.equal(result.unread, '1');
            await expect.poll(() => fixture('progress')).toBe(sixth);

            await help.evaluate(() => window.scrollTo(0, 0));
            await expect.poll(() => help.evaluate(() => window.scrollY)).toBe(0);
            const seventh = await fixture('messages', 'while reading above the live edge');
            await expect(help.locator('#new-messages')).toBeVisible();
            assert.equal(await fixture('progress'), sixth);
            const oldPoll = await holdResponse(help, '/updates');
            try {
                await oldPoll.ready();
                await help.route('**/read', route => route.fulfill({status: 503, contentType: 'application/json',
                    body: JSON.stringify({error: 'temporary fixture failure'})}), {times: 1});
                await help.locator('#new-messages').click();
                await expect.poll(() => fixture('progress')).toBe(seventh);
                await expect(unread(help)).toHaveAttribute('data-count', '0');
                await observeCount(help);
            } finally {
                await oldPoll.release();
            }
            await help.waitForRequest('**/updates?**');
            assert.ok(!(await help.evaluate(() => window.countChanges)).includes('1'), 'Old poll restored a read count');

            const oldAck = await holdResponse(help, '/read');
            let ninth;
            try {
                await fixture('messages', 'eighth, displayed before scroll');
                await oldAck.ready();
                await help.evaluate(() => window.scrollTo(0, 0));
                await expect.poll(() => help.evaluate(() => window.scrollY)).toBe(0);
                ninth = await fixture('messages', 'ninth, after the saved acknowledgement');
                await expect(unread(help)).toHaveAttribute('data-count', '1');
                await expect(help.locator('#new-messages')).toBeVisible();
                await observeCount(help);
            } finally {
                await oldAck.release();
            }
            await help.waitForRequest('**/updates?**');
            assert.ok(!(await help.evaluate(() => window.countChanges)).includes('0'), 'Delayed ACK erased a new unread count');
            await expect(unread(list)).toHaveAttribute('data-count', '1');
            await help.locator('#new-messages').click();
            await expect.poll(() => fixture('progress')).toBe(ninth);
            await expect(unread(help)).toHaveAttribute('data-count', '0');
        } finally {
            release();
        }
        await expect(unread(list)).toHaveAttribute('data-count', '0');
    });
}

run().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => replies.close());
