const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket, replayFrame, holdSocketFrame} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout: 15000});
const fixtureInput = readline.createInterface({input: process.stdin});
const input = fixtureInput[Symbol.asyncIterator]();
const home = 'https://localhost:44444/history';
const mode = process.argv[2];

async function fixture(command, ...args) {
    process.stdout.write(JSON.stringify([command, ...args]) + '\n');
    const line = await input.next();
    assert.ok(!line.done, 'IRC fixture stopped');
    return JSON.parse(line.value);
}

async function signIn(page) {
    await page.goto(home);
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in'}).click();
    await page.locator('#composer').waitFor();
}

const rows = page => page.locator('tbody tr');
const text = (page, body) => page.getByText(body, {exact: true}).and(page.locator('tbody pre'));
const arrivals = page => page.getByRole('button', {name: /new messages/i});

async function exchange(page) {
    const send = page.locator('#send');
    await page.locator('#draft').fill('A from browser');
    // Hold the POST response until the user has pressed Send a second time.
    let release;
    const held = new Promise(resolve => { release = resolve; });
    await page.route('**/send', async route => {
        const response = await route.fetch();
        await held;
        await route.fulfill({response});
    }, {times: 1});
    await send.click();
    try {
        await expect(send).toBeDisabled();
        await send.evaluate(button => button.click());
        assert.equal(await fixture('receipt', 'A from browser'), 1);
    } finally {
        release();
    }
    await fixture('messages', 'B from peer');
    await expect(text(page, 'B from peer')).toHaveCount(1);
    await expect(page.locator('#send-status')).toHaveText('Sent to IRC.');
    await checkExchange(page);
    assert.equal(await fixture('receipt', 'A from browser'), 1);
    await page.reload();
    await checkExchange(page);
    await page.getByRole('button', {name: 'Sign out'}).click();
    await signIn(page);
    await checkExchange(page);
}

async function checkExchange(page) {
    const exchange = rows(page).filter({has: page.locator('pre', {hasText: /^(A from browser|B from peer)$/})});
    await expect(exchange.locator('pre')).toHaveText(['A from browser', 'B from peer']);
    await expect(exchange.locator('[data-submission-id]')).toBeHidden();
    await expect(exchange.locator('td:nth-child(2)')).toHaveText(['Collector', 'Peer']);
}

async function snapshotRaces(page) {
    // The document has its HTTPS snapshot, but its deferred client has not opened the socket yet.
    await page.route('**/live.js', async route => {
        await fixture('messages', 'arrived during page load');
        await route.continue();
    }, {times: 1});
    await page.goto(home);
    await expect(text(page, 'arrived during page load')).toHaveCount(1);

    await readySocket(page);
    await readySocket(page, 'account.open');
    const held = await holdSocketFrame(page, 'conversation.batch');
    try {
        await fixture('messages', 'arrived during pending delivery');
        await held.ready();
        await expect(text(page, 'arrived during pending delivery')).toHaveCount(0);
    } finally {
        await held.release();
    }
    await expect(text(page, 'arrived during pending delivery')).toHaveCount(1);
    // Remain idle for more than two of the old polling intervals.
    await new Promise(resolve => setTimeout(resolve, 3500));
    assert.deepEqual(await page.evaluate(() => window.socketProbe.connections.map(s => s.readyState)), [1]);
}

async function failures(page) {
    const draft = page.locator('#draft');
    const send = page.locator('#send');
    await draft.fill('held through rejoin');
    await fixture('disconnect');
    await expect(send).toBeDisabled();
    await expect(page.getByRole('region', {name: 'Collection status', exact: true})).toContainText(/stopped|waiting/i);
    await expect(draft).toHaveValue('held through rejoin');
    await expect(text(page, 'B from peer')).toHaveCount(1);
    await fixture('rejoin');
    await expect(send).toBeEnabled();
    assert.ok(!(await fixture('writes')).includes('PRIVMSG #send :held through rejoin'));
    await send.click();
    assert.equal(await fixture('receipt', 'held through rejoin'), 1);
    await expect(draft).toHaveValue('');
    await draft.fill('moderated reply');
    await send.click();
    await expect(page.locator('#send-status')).toContainText(/moderated/i);
    await expect(draft).toHaveValue('moderated reply');
    await expect(rows(page).filter({hasText: 'moderated reply'})).toContainText(/moderated.*moderated/is);

    // Lose the POST response after the server receives it, and hold result reads across the loss.
    await draft.fill('interrupted reply');
    let disconnected = true;
    const interruptRead = route => disconnected ? route.abort('internetdisconnected') : route.continue();
    await page.evaluate(() => { window.socketProbe.drop = 'conversation.batch'; });
    await page.route('**/submission?**', interruptRead);
    await page.route('**/send', async route => {
        await route.fetch();
        await route.abort('internetdisconnected');
    }, {times: 1});
    await send.click();
    await expect(page.locator('#send-status')).toContainText(/outcome unknown/i);
    await expect(draft).toHaveValue('interrupted reply');
    assert.equal(await fixture('receipt', 'interrupted reply'), 1);
    disconnected = false;
    // A fresh subscription must recover the saved send result without posting it again.
    await page.evaluate(() => {
        window.socketProbe.drop = null;
        window.socketProbe.connections.at(-1).close();
    });
    await expect(draft).toHaveValue('');
    await expect(text(page, 'interrupted reply')).toHaveCount(1);
    assert.equal((await fixture('writes')).filter(line => line === 'PRIVMSG #send :interrupted reply').length, 1);
    await page.unroute('**/submission?**', interruptRead);

    // Neither a lost POST nor a transient lookup error generates a conversation event.
    // A quiet, healthy socket must still allow the saved attempt to be reconciled.
    const connections = await page.evaluate(() => window.socketProbe.connections.length);
    await draft.fill('lost before reaching the server');
    await page.route('**/send', route => route.abort('connectionreset'), {times: 1});
    await page.route('**/submission?**', route => route.fulfill({status: 503, json: {error: 'Unavailable'}}), {times: 1});
    const missing = page.waitForResponse(r => new URL(r.url()).pathname === '/submission' && r.status() === 404);
    await send.click();
    await missing;
    await expect(send).toBeEnabled();
    await expect(draft).toHaveValue('lost before reaching the server');
    assert.equal(await page.evaluate(() => window.socketProbe.connections.length), connections);
    assert.ok(!(await fixture('writes')).includes('PRIVMSG #send :lost before reaching the server'));
}

async function disconnectWeb(page) {
    const previous = await page.evaluate(() => {
        window.socketProbe.outage = true;
        const sockets = window.socketProbe.connections;
        for (const socket of sockets) if (socket.readyState !== WebSocket.CLOSED) socket.close();
        return sockets.length;
    });
    await expect.poll(() => page.evaluate(n => window.socketProbe.connections.slice(0, n).map(s => s.readyState),
        previous)).toEqual(Array(previous).fill(3));
    await page.context().setOffline(true);
}

async function restoreWeb(page) {
    await page.evaluate(() => { window.socketProbe.outage = false; });
    await page.context().setOffline(false);
}

async function reading(page, earlier) {
    const prefix = earlier ? 'earlier arrival ' : 'scrolled arrival ';
    if (earlier) await page.getByRole('link', {name: 'Earlier messages', exact: true}).click();
    await page.locator('#draft').fill('unfinished reply');
    const anchor = rows(page).nth(28).locator('pre');
    await anchor.evaluate(el => el.scrollIntoView({block: 'center'}));
    const top = () => anchor.evaluate(el => el.getBoundingClientRect().top);
    const initialTop = await top();
    const initialPassage = await anchor.textContent();
    await readySocket(page);
    await disconnectWeb(page);
    try {
        await expect(page.locator('#live-status')).toContainText(/reconnecting/i);
        await fixture('messages', prefix + 1, prefix + 2, prefix + 3);
        await restoreWeb(page);
        await expect(arrivals(page)).toContainText(/\b3\b/);
        const saved = await page.evaluate(() => {
            const {latest} = window.socketProbe;
            return [latest['conversation.open'], latest['conversation.batch']].find(
                m => m?.data.entries.some(e => e.text.endsWith('arrival 3')));
        });
        assert.ok(saved, 'Expected recovered entries in a conversation result or event');
        // A queued event with the same position must not count those messages twice.
        await replayFrame(page, {type: 'event', event: 'conversation.batch', data: saved.data});
        await expect(arrivals(page)).toContainText(/\b3\b/);
        assert.equal(await anchor.textContent(), initialPassage);
        assert.ok(Math.abs(await top() - initialTop) <= 2, 'Visible passage moved');
        await arrivals(page).click();
        const incoming = page.locator('tbody pre').filter({hasText: prefix});
        await expect(incoming).toHaveText([1, 2, 3].map(i => prefix + i));
        await expect(arrivals(page)).toBeHidden();
        await expect(incoming.last()).toBeInViewport();
        await expect(page.locator('#draft')).toHaveValue('unfinished reply');
    } finally {
        await restoreWeb(page);
    }
}

async function catchUp(page) {
    await readySocket(page);
    const draft = page.locator('#draft');
    await draft.fill('draft while offline');
    await draft.focus();
    await disconnectWeb(page);
    const messages = Array.from({length: 107}, (_, i) => 'offline peer ' + i);
    await fixture('messages', ...messages);
    await expect(page.locator('#live-status')).toContainText(/reconnecting/i);
    await expect(page.locator('tbody pre').filter({hasText: 'offline peer'})).toHaveCount(0);
    // Establish follow mode before reconnecting can deliver the backlog.
    await page.evaluate(async () => {
        window.scrollTo(0, document.documentElement.scrollHeight);
        await new Promise(requestAnimationFrame);
    });
    await restoreWeb(page);
    const latest = page.locator('tbody pre').filter({hasText: 'offline peer'});
    await expect(latest.last()).toHaveText(messages.at(-1));
    await expect(latest).toHaveText(messages);
    await expect(latest.last()).toBeInViewport();
    await expect(draft).toBeFocused();
    await expect(draft).toHaveValue('draft while offline');
    await fixture('messages', '\x01ACTION <hello> & goodbye\x01');
    await expect(page.locator('tbody em')).toContainText('* Peer <hello> & goodbye');
}

async function restoreHistory(page) {
    await page.locator('#draft').fill('draft before leaving this page');
    await page.goto('about:blank');
    await fixture('messages', 'received while away from history');
    await page.goBack();
    await readySocket(page);
    await expect(text(page, 'received while away from history')).toHaveCount(1);
    await expect(page.locator('#draft')).toHaveValue('draft before leaving this page');
    await fixture('messages', 'received after returning to history');
    await expect(text(page, 'received after returning to history')).toHaveCount(1);
    assert.equal(await page.evaluate(() => window.socketProbe.connections.filter(s => s.readyState === 1).length), 1);
}

async function privacy(page, context) {
    const second = await context.newPage();
    await second.goto(home);
    await second.getByRole('button', {name: 'Sign out'}).click();
    await fixture('messages', 'only after signing back in');
    await expect(page.locator('#send')).toBeDisabled();
    await expect(text(page, 'only after signing back in')).toHaveCount(0);
    await page.locator('#draft').fill('signed out write');
    await page.locator('#composer').evaluate(form => form.requestSubmit());
    assert.ok(!(await fixture('writes')).includes('PRIVMSG #send :signed out write'));
    await signIn(second);
    await expect(text(second, 'only after signing back in')).toHaveCount(1);
    await second.close();
}

async function main() {
    const browser = await chromium.launch({channel: process.argv[3], ignoreDefaultArgs: ['--disable-back-forward-cache']});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true, viewport: {width: 1000, height: 700}});
        const page = await context.newPage();
        page.setDefaultTimeout(15000);
        await watchSocket(page);
        const polls = [];
        page.on('request', request => {
            const path = new URL(request.url()).pathname;
            if (['/updates', '/unread', '/unread-channels/updates', '/mentions/updates'].includes(path))
                polls.push(path);
        });
        await signIn(page);
        if (mode === 'reopened') {
            if (!await text(page, 'A from browser').count()) {
                await page.getByRole('link', {name: 'Earlier messages', exact: true}).click();
            }
            await checkExchange(page);
            assert.deepEqual(await fixture('writes'), []);
        } else {
            if (mode === 'empty') await expect(rows(page)).toHaveCount(0);
            else {
                await page.getByRole('link', {name: 'Messages before this interruption'}).first().click();
                await expect(rows(page).last().locator('pre')).toHaveText('prior 014');
                await page.getByRole('link', {name: 'Refresh to latest'}).click();
                await expect(rows(page).last().locator('pre')).toHaveText('prior 224');
            }
            await exchange(page);
            if (mode === 'empty') {
                await snapshotRaces(page);
                await failures(page);
            }
            else {
                await reading(page, false);
                await reading(page, true);
                await catchUp(page);
                await restoreHistory(page);
            }
            await privacy(page, context);
        }
        assert.deepEqual(polls, [], 'Conversation page issued periodic HTTP update requests');
        console.error('PASS Chromium live history (' + mode + ')');
    } finally {
        await browser.close();
    }
}

main().catch(error => {console.error(error); process.exitCode = 1;}).finally(() => fixtureInput.close());
