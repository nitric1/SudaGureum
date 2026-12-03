const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket, replayFrame, holdSocketFrame, holdSocketRequest} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout: 15000});
const fixtureInput = readline.createInterface({input: process.stdin});
const input = fixtureInput[Symbol.asyncIterator]();
const home = 'https://localhost:44444/history';
const mode = process.argv[2];
const peerReply = `B from peer êµ¬ë¦„ "<markup>" & 'reply'`;

async function fixture(command, ...args) {
    process.stdout.write(JSON.stringify([command, ...args]) + '\n');
    const line = await input.next();
    assert.ok(!line.done, 'IRC fixture stopped');
    return JSON.parse(line.value);
}

async function signIn(page) {
    await page.goto(home);
    await expect(page.getByRole('heading', {name: 'Sign in (' + mode + ')', exact: true})).toBeVisible();
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in'}).click();
    await page.locator('#composer').waitFor();
}

const rows = page => page.locator('tbody tr');
const text = (page, body) => page.getByText(body, {exact: true}).and(page.locator('tbody pre'));
const messageRow = (page, body) => rows(page).filter({has: page.getByText(body, {exact: true}).and(page.locator('pre'))});
const arrivals = page => page.getByRole('button', {name: /new messages/i});

async function exchange(page) {
    const send = page.locator('#send');
    await page.locator('#draft').fill('A from browser');
    await readySocket(page);
    const held = await holdSocketFrame(page, 'submission.send');
    // Inspect the row before the browser can receive any server frame.
    const local = await send.evaluate(button => {
        button.click();
        const row = document.querySelector('#history-attempts tr');
        window.pendingSendRow = row;
        return {state: row.dataset.sendState, id: row.dataset.submissionId, archive: row.dataset.archiveId,
            background: getComputedStyle(row).backgroundColor, nick: row.cells[1].textContent,
            cells: row.cells.length, text: row.querySelector('pre').textContent};
    });
    assert.match(local.id, /^[0-9a-f]{32}$/);
    assert.deepEqual({...local, id: undefined}, {state: 'pending', id: undefined, archive: undefined,
        background: 'rgb(238, 239, 236)', nick: '', cells: 3, text: 'A from browser'});
    try {
        await held.ready();
        await expect(send).toBeDisabled();
        await send.evaluate(button => button.click());
        assert.equal(await fixture('receipt', 'A from browser'), 1);
        const archived = page.locator('tr[data-submission-id="' + local.id + '"]');
        await expect(archived).toHaveAttribute('data-send-state', 'sent');
        await expect(archived).toHaveCount(1);
        assert.equal(await archived.evaluate(row => row === window.pendingSendRow), true);
    } finally { await held.release(); }
    await fixture('messages', peerReply);
    await expect(text(page, peerReply)).toHaveCount(1);
    await expect(page.locator('#send-status')).toBeEmpty();
    await checkExchange(page);
    assert.equal(await fixture('receipt', 'A from browser'), 1);
    await page.reload();
    await checkExchange(page);
    await page.getByLabel('Account settings', {exact: true}).click();
    await page.getByRole('button', {name: 'Sign out'}).click();
    await signIn(page);
    await checkExchange(page);
}

async function checkExchange(page) {
    const exchange = rows(page).filter({has: page.getByText('A from browser', {exact: true})
        .or(page.getByText(peerReply, {exact: true}))});
    await expect(exchange.locator('pre')).toHaveText(['A from browser', peerReply]);
    await expect(exchange.locator('.submission-detail')).toBeHidden();
    await expect(exchange.locator('td:nth-child(2)')).toHaveText(['Collector', 'Peer']);
    const backgrounds = await exchange.evaluateAll(messages => messages.map(row => getComputedStyle(row).backgroundColor));
    assert.equal(backgrounds[0], backgrounds[1], 'A completed send has normal row styling');
}

async function snapshotRaces(page) {
    // Layout must be ready before the first live-end measurement, including a cold stylesheet.
    await page.route('**/history.css', async route => {
        await fixture('messages', 'arrived during cold stylesheet');
        await new Promise(resolve => setTimeout(resolve, 500));
        await route.continue();
    }, {times: 1});
    await page.goto(home);
    await expect(text(page, 'arrived during cold stylesheet')).toHaveCount(1);
    const coldConversation = await page.locator('#composer input[name="conversation"]').inputValue();
    await expect.poll(async () => {
        const response = await page.request.get(new URL('/unread', page.url()).href);
        return (await response.json()).conversations.find(row => row.conversation === coldConversation).unread;
    }).toBe('0');
    // The document has its HTTPS snapshot, but its deferred client has not opened the socket yet.
    await page.route('**/live.js', async route => {
        await fixture('messages', 'arrived during page load');
        await route.continue();
    }, {times: 1});
    await page.goto(home);
    await expect(text(page, 'arrived during page load')).toHaveCount(1);
    const conversation = await page.locator('#composer input[name="conversation"]').inputValue();
    await expect.poll(async () => {
        const response = await page.request.get(new URL('/unread', page.url()).href);
        return (await response.json()).conversations.find(row => row.conversation === conversation).unread;
    }).toBe('0');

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
    await expect(page.locator('#collection-status')).toContainText(/stopped|waiting/i);
    await expect(draft).toHaveValue('held through rejoin');
    await expect(text(page, peerReply)).toHaveCount(1);
    await fixture('rejoin');
    await expect(send).toBeEnabled();
    assert.ok(!(await fixture('writes')).includes('PRIVMSG #send :held through rejoin'));
    await send.click();
    assert.equal(await fixture('receipt', 'held through rejoin'), 1);
    await expect(draft).toHaveValue('');
    await draft.fill('moderated reply');
    await send.click();
    const failed = messageRow(page, 'moderated reply');
    await expect(failed).toHaveAttribute('data-send-state', 'failed');
    await expect(failed.locator('.submission-detail')).toContainText('Channel is moderated');
    await expect(failed.locator('.submission-warning')).toBeVisible();
    await expect(failed).toHaveCSS('background-color', 'rgb(251, 239, 214)');
    await expect(page.locator('#send-status')).toBeEmpty();
    await expect(draft).toHaveValue('');
    await failed.getByRole('button', {name: 'Use text as draft'}).click();
    await expect(draft).toHaveValue('moderated reply');
    const failedId = await failed.getAttribute('data-submission-id');
    await fixture('allow-moderated');
    await send.click(); await expect(draft).toHaveValue('');
    await expect(failed).toHaveCount(2);
    await expect(failed.locator('.submission-warning')).toHaveCount(1);
    await expect(failed.filter({has: page.locator('.submission-warning')})).toHaveAttribute('data-submission-id', failedId);
    await expect(failed.and(page.locator('[data-send-state="sent"]'))).toHaveCount(1);
    assert.equal((await fixture('writes')).filter(line => line === 'PRIVMSG #send :moderated reply').length, 2);
    await savedFailureFallback(page, failedId);
    await expect(send).toBeEnabled();
    await expect(failed).toHaveCount(2);
    await expect(failed.filter({has: page.locator('.submission-warning')})).toHaveAttribute('data-submission-id', failedId);

    // Lose the WSS result after IRC received it. Conversation delivery is lost with it.
    await draft.fill('interrupted reply');
    await page.evaluate(() => { window.socketProbe.drop = 'conversation.batch'; });
    const held = await holdSocketFrame(page, 'submission.send');
    await send.click();
    await held.ready();
    await expect(draft).toHaveValue('');
    assert.equal(await fixture('receipt', 'interrupted reply'), 1);
    await page.evaluate(() => {
        window.socketProbe.outage = true;
        window.socketProbe.connections.at(-1).close();
    });
    const interrupted = messageRow(page, 'interrupted reply');
    await expect(interrupted.locator('.submission-detail')).toContainText(/outcome unknown/i);
    await expect(interrupted.getByRole('button', {name: 'Use text as draft'})).toBeVisible();
    await expect(draft).toHaveValue('');
    await fixture('messages', 'reply during interrupted send');
    // Keep the archive entries but omit this outcome from the resumed snapshot.
    // This exercises the independent saved-result lookup for a lost reply.
    const reconnect = await holdSocketFrame(page, 'conversation.open');
    await page.evaluate(() => { window.socketProbe.outage = false; });
    await reconnect.ready();
    const interruptedId = await interrupted.getAttribute('data-submission-id');
    await page.evaluate(id => {
        const submissions = window.socketProbe.hold.frame.data.state.submissions;
        submissions.changes = submissions.changes.filter(change => change.id !== id);
    }, interruptedId);
    await reconnect.release();
    await page.evaluate(() => { window.socketProbe.drop = null; });
    await expect(send).toBeEnabled();
    await expect(draft).toHaveValue('');
    await expect(text(page, 'interrupted reply')).toHaveCount(1);
    await expect(text(page, 'reply during interrupted send')).toHaveCount(1);
    assert.equal((await fixture('writes')).filter(line => line === 'PRIVMSG #send :interrupted reply').length, 1);
    assert.ok(await page.evaluate(() => window.socketProbe.requests.some(r => r.op === 'submission.get')));

    // A failed reservation and one temporary lookup failure on a quiet healthy socket retain text.
    const connections = await page.evaluate(() => window.socketProbe.connections.length);
    await draft.fill('lost before reaching the server');
    await page.evaluate(() => {
        window.socketProbe.errors['submission.send'] = ['unavailable'];
        window.socketProbe.errors['submission.get'] = ['unavailable'];
    });
    await send.click();
    await expect.poll(() => page.evaluate(() => window.socketProbe.latest['submission.get']?.error?.code))
        .toBe('submission_not_found');
    await expect(send).toBeEnabled();
    const absent = messageRow(page, 'lost before reaching the server').and(page.locator('#history-attempts tr'));
    await expect(absent).toHaveCount(1);
    await expect(absent).toHaveAttribute('data-send-state', 'failed');
    await expect(absent.locator('.submission-detail')).toContainText('The server has no saved submission');
    assert.equal(await absent.getAttribute('data-archive-id'), null);
    await expect(draft).toHaveValue('');
    assert.equal(await page.evaluate(() => window.socketProbe.connections.length), connections);
    await page.reload(); await expect(send).toBeEnabled();
    await expect(draft).toHaveValue('');
    await absent.getByRole('button', {name: 'Use text as draft'}).click();
    await expect(draft).toHaveValue('lost before reaching the server');
    assert.ok(!(await fixture('writes')).includes('PRIVMSG #send :lost before reaching the server'));

}

async function savedFailureFallback(page, archivedId) {
    const body = 'stored attempt with no archive <message>';
    const diagnostic = 'IRC refused before writing & archiving';
    const attemptId = await fixture('save-refused-attempt', body, diagnostic);
    const archived = 'tr[data-submission-id="' + archivedId + '"]';
    const attempt = '#history-attempts tr[data-submission-id="' + attemptId + '"]';
    const visibleArchive = (view) => view.locator(archived + ':visible');
    const checkUnenhancedHistory = async view => {
        await expect(visibleArchive(view)).toHaveCount(1);
        await expect(visibleArchive(view)).toHaveAttribute('data-archive-id', /^[1-9][0-9]*$/);
        await expect(visibleArchive(view).locator('p[data-submission-id="' + archivedId + '"]')).toBeVisible();
        await expect(visibleArchive(view).locator('.submission-detail')).toContainText('Channel is moderated');
        await expect(view.locator('#history-attempts ' + archived)).toHaveCount(1);
        await expect(view.locator(attempt)).toHaveCount(1);
        await expect(view.locator(attempt)).toBeHidden();
    };

    const staticContext = await page.context().browser().newContext({
        storageState: await page.context().storageState(), ignoreHTTPSErrors: true, javaScriptEnabled: false
    });
    try {
        const staticPage = await staticContext.newPage(); await staticPage.goto(page.url());
        await checkUnenhancedHistory(staticPage);
        const details = staticPage.locator('#saved-send-attempts');
        const saved = details.locator('li').filter({hasText: body});
        await expect(saved).toBeHidden();
        await details.locator('summary').click();
        await expect(saved).toBeVisible();
        await expect(saved.locator('pre')).toHaveText(body);
        await expect(saved.locator('p')).toContainText(diagnostic);
        await checkUnenhancedHistory(staticPage);
    } finally { await staticContext.close(); }

    let resume;
    const hydration = new Promise(resolve => { resume = resolve; });
    await page.route('**/history.js', async route => { await hydration; await route.continue(); }, {times: 1});
    try {
        await page.reload({waitUntil: 'commit'});
        await readySocket(page, 'account.open');
        await expect(page.locator('#history-attempts')).toHaveAttribute('hidden', '');
        await checkUnenhancedHistory(page);
        await expect(page.locator('#saved-send-attempts')).toHaveCount(0);
    } finally { resume(); }
    await expect(page.locator(archived)).toHaveCount(1);
    await expect(visibleArchive(page).locator('.submission-warning')).toBeVisible();
    const savedAttempt = page.locator(attempt);
    await expect(savedAttempt).toHaveCount(1);
    await expect(savedAttempt).toHaveAttribute('data-send-state', 'failed');
    await expect(savedAttempt.locator('.submission-warning')).toBeVisible();
    await expect(savedAttempt.locator('pre')).toHaveText(body);
    await expect(savedAttempt.locator('.submission-detail')).toContainText(diagnostic);
    await expect(page.locator('#send')).toBeEnabled();
    assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'account.open').length), 1);
    await savedAttempt.getByRole('button', {name: 'Use text as draft'}).click();
    await expect(page.locator('#draft')).toHaveValue(body);
}

async function localAttemptInExactContext(page) {
    const id = await page.locator('tr[data-archive-id]').nth(25).getAttribute('data-archive-id');
    const conversation = await page.locator('#composer input[name="conversation"]').inputValue();
    const latest = page.url();
    const fragment = 'message-' + id;
    await page.goto(home + '?conversation=' + conversation + '&message=' + id + '#' + fragment);
    const anchor = page.locator('#' + fragment);
    await expect(anchor).toBeInViewport();
    await readySocket(page);
    const send = page.locator('#send'), draft = page.locator('#draft');
    await expect(send).toBeEnabled(); await draft.fill('local attempt while reading exact history');
    const top = () => anchor.evaluate(row => row.getBoundingClientRect().top);
    const before = await top();
    const archiveCount = await page.locator('tr[data-archive-id]').count();
    await page.evaluate(() => { window.socketProbe.errors['submission.send'] = ['invalid_content']; });
    const state = await send.evaluate(button => {
        button.click();
        return document.querySelector('#history-attempts tr')?.dataset.sendState;
    });
    assert.equal(state, 'pending');
    await expect(messageRow(page, 'local attempt while reading exact history')).toHaveAttribute('data-send-state', 'failed');
    assert.ok(Math.abs(await top() - before) <= 1, 'Appending the local attempt moved the exact archive row');
    await expect(page.locator('tr[data-archive-id]')).toHaveCount(archiveCount);
    assert.equal(new URL(page.url()).hash, '#' + fragment);
    await draft.fill('sent from exact history');
    const held = await holdSocketFrame(page, 'submission.send');
    await send.click(); await held.ready();
    assert.equal(await fixture('receipt', 'sent from exact history'), 1);
    await expect(messageRow(page, 'sent from exact history')).toHaveCount(0);
    await held.release(); await expect(draft).toHaveValue('');
    await expect(messageRow(page, 'sent from exact history')).toHaveCount(0);
    await expect(page.locator('tr[data-archive-id]')).toHaveCount(archiveCount);
    assert.ok(Math.abs(await top() - before) <= 1, 'Completing an off-passage send moved the exact archive row');
    assert.equal(await page.evaluate(() => window.socketProbe.requests.some(r => r.op === 'conversation.read')), false);
    await page.goto(latest);
    await expect(messageRow(page, 'sent from exact history')).toHaveAttribute('data-archive-id', /^[1-9][0-9]*$/);
}

async function readAboveLocalAttempts(page) {
    const previousViewport = page.viewportSize();
    await page.setViewportSize({width: 390, height: 340});
    const draft = page.locator('#draft'), send = page.locator('#send');
    const log = page.locator('#history-log');
    for (let index = 0; index < 3; ++index) {
        const body = 'Long rejected attempt ' + index + ' ' + 'x'.repeat(420);
        await page.evaluate(() => { window.socketProbe.errors['submission.send'] = ['invalid_content']; });
        await draft.fill(body); await send.click();
        await expect(messageRow(page, body)).toHaveAttribute('data-send-state', 'failed');
    }
    await log.evaluate(element => { element.scrollTop = element.scrollHeight; });
    await fixture('messages', 'newest archive above local failures');
    const row = messageRow(page, 'newest archive above local failures');
    await expect(row).toHaveAttribute('data-archive-id', /^[1-9][0-9]*$/);
    await expect(row).not.toBeInViewport();
    const id = await row.getAttribute('data-archive-id');
    const didRead = () => page.evaluate(displayed => window.socketProbe.requests.some(request =>
        request.op === 'conversation.read' && request.params.displayed === displayed), id);
    assert.equal(await didRead(), false);
    await expect(arrivals(page)).toBeVisible();
    await arrivals(page).click();
    await expect(row).toBeInViewport();
    assert.ok(await log.evaluate(element => element.scrollHeight - element.scrollTop - element.clientHeight > 8));
    await expect.poll(didRead).toBe(true);
    await expect(arrivals(page)).toBeHidden();
    await page.setViewportSize(previousViewport);
    await draft.fill('after reading above local failures'); await send.click();
    await expect(draft).toHaveValue('');
    await page.reload();
}

async function terminalOutsideRecentHistory(page) {
    const body = 'terminal result outside the displayed archive';
    const draft = page.locator('#draft');
    const held = await holdSocketRequest(page, 'submission.send');
    await draft.fill(body); await page.locator('#send').click();
    const {params: {id}} = await held.ready();
    const row = page.locator('tr[data-submission-id="' + id + '"]');
    await expect(row).toHaveAttribute('data-send-state', 'pending');
    // Model an archive entry outside the recent window while keeping live outcomes intact.
    await page.evaluate(id => {
        const socket = window.socketProbe.connections.at(-1), deliver = socket.onmessage;
        socket.onmessage = event => {
            const frame = JSON.parse(event.data);
            const entry = frame.data?.entries?.find(item => item.submission === id);
            if (!entry) { deliver.call(socket, event); return; }
            window.omittedArchive = entry.id;
            frame.data.entries = frame.data.entries.filter(item => item !== entry);
            deliver.call(socket, new MessageEvent('message', {data: JSON.stringify(frame)}));
        };
    }, id);
    await held.release();
    assert.equal(await fixture('receipt', body), 1);
    await expect(draft).toHaveValue('');
    const archiveId = await page.waitForFunction(() => window.omittedArchive).then(handle => handle.jsonValue());
    await expect(row).toHaveCount(0);
    await page.reload();
    await expect(row).toHaveAttribute('data-archive-id', archiveId);
    await expect(row).toHaveAttribute('data-send-state', 'sent');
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
        await expect(page.locator('#live-status')).toContainText('Recovered 3 incoming messages');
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
        document.getElementById('history-log').scrollTo(0, document.getElementById('history-log').scrollHeight);
        await new Promise(requestAnimationFrame);
    });
    await restoreWeb(page);
    const latest = page.locator('tbody pre').filter({hasText: 'offline peer'});
    await expect(latest.last()).toHaveText(messages.at(-1));
    await expect(latest).toHaveText(messages);
    await expect(page.locator('#live-status')).toContainText('Recovered 107 incoming messages');
    await expect(latest.last()).toBeInViewport();
    await expect(draft).toBeFocused();
    await expect(draft).toHaveValue('draft while offline');
    await fixture('messages', '\x01ACTION <hello> & goodbye\x01');
    await expect(page.locator('tbody em')).toContainText('* Peer <hello> & goodbye');
}

async function restoreHistory(page) {
    await page.locator('#draft').fill('draft before leaving this page');
    // Chrome can choose a reload on Back. Exercise the persisted-document handlers as well.
    await page.evaluate(() => window.dispatchEvent(new PageTransitionEvent('pagehide', {persisted: true})));
    await expect.poll(() => page.evaluate(() => window.socketProbe.connections.at(-1).readyState)).toBe(3);
    await fixture('messages', 'received while history was suspended');
    await page.evaluate(() => window.dispatchEvent(new PageTransitionEvent('pageshow', {persisted: true})));
    await expect(text(page, 'received while history was suspended')).toHaveCount(1);
    await expect(page.locator('#live-status')).toContainText('Recovered 1 incoming message.');
    await expect(page.locator('#draft')).toHaveValue('draft before leaving this page');
    await expect(page.locator('#send')).toBeEnabled();
    assert.equal(await page.evaluate(() => window.socketProbe.connections.filter(s => s.readyState === 1).length), 1);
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
    await second.getByLabel('Account settings', {exact: true}).click();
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

async function nicknameWidthAt280(page) {
    const viewport = page.viewportSize();
    await page.setViewportSize({width: 280, height: viewport.height});
    try {
        const [fitting, clipped] = await page.locator('.history-nickname').last().evaluate(label => {
            const {fontFamily, fontSize, fontWeight} = getComputedStyle(label);
            const context = document.createElement('canvas').getContext('2d');
            context.font = fontWeight + ' ' + fontSize + ' ' + fontFamily;
            const glyphWidth = context.measureText('N'.repeat(20)).width / 20;
            return [145, 160].map(width => 'N'.repeat(Math.round(width / glyphWidth)));
        });
        await fixture('irc', ':' + fitting + '!u@local PRIVMSG #send :Nickname below the cap',
            ':' + clipped + '!u@local PRIVMSG #send :Nickname above the cap');
        const short = messageRow(page, 'Nickname below the cap').locator('.history-nickname');
        const long = messageRow(page, 'Nickname above the cap').locator('.history-nickname');
        await expect(short).toHaveText(fitting);
        await expect(long).toHaveText(clipped);

        const measure = name => name.evaluate(label => {
            const range = document.createRange();
            range.selectNodeContents(label);
            return {text: range.getBoundingClientRect().width, visible: label.clientWidth,
                scroll: label.scrollWidth, track: label.parentElement.getBoundingClientRect().width};
        });
        const shorter = await measure(short), longer = await measure(long);
        assert.ok(shorter.text > 140 && shorter.text <= 150, 'Fixture must straddle the old cap: ' + shorter.text);
        assert.equal(shorter.scroll, shorter.visible, 'A nickname within 150px was truncated');
        assert.ok(longer.text > 150 && longer.scroll > longer.visible, 'The longer nickname must be truncated');
        assert.equal(shorter.track, 150);
        assert.equal(longer.track, 150);

        const overlay = page.locator('#history-nickname-overlay');
        await short.hover();
        await expect(overlay).toBeHidden();
        await long.scrollIntoViewIfNeeded();
        const layout = () => page.locator('#history-log').evaluate(log => {
            const doc = document.documentElement;
            return {viewport: doc.clientWidth, pageWidth: doc.scrollWidth, clientWidth: log.clientWidth,
                scrollWidth: log.scrollWidth, scrollLeft: log.scrollLeft, scrollTop: log.scrollTop};
        });
        const before = await layout();
        assert.equal(before.pageWidth, before.viewport, 'History caused page overflow');
        assert.equal(before.scrollWidth, before.clientWidth, 'History caused log overflow');
        await long.hover();
        await expect(overlay).toHaveText(clipped);
        await expect(overlay).toBeVisible();
        assert.deepEqual(await layout(), before);
        await page.mouse.move(0, 0);
        await expect(overlay).toBeHidden();
    } finally {
        await page.setViewportSize(viewport);
    }
    console.error('PASS Chromium nickname fitting, ellipsis and hover at 280px');
}



async function rosterChecks(page) {
    const panel = page.locator('#channel-members'), count = page.locator('#members-count');
    const members = page.locator('#members-list .member-nickname');
    const irc = (...lines) => fixture('irc', ...lines);
    const names = (values, end = true) => fixture('names', values, end);
    await expect(panel).toHaveAttribute('data-state', 'loading');
    await expect(count).toHaveText('');
    await names(['@Collector', 'Alice', 'ALICE', 'Gone', 'Old', '<img>'], false);
    await irc(':Gone!u@h PART #send', ':Old!u@h NICK New', ':Bob!u@h JOIN #send');
    await names(['Gone', 'Old', 'Alice']);
    await expect(panel).toHaveAttribute('data-state', 'loading');
    await names(['Alice', 'New', 'Bob', '<img>']);
    await expect(count).toHaveText('(5)');
    await fixture('messages', 'read with collapsed member actions');
    const selectedConversation = await page.locator('#composer input[name="conversation"]').inputValue();
    await expect.poll(async () => {
        const response = await page.request.get(new URL('/unread', page.url()).href);
        return (await response.json()).conversations.find(row => row.conversation === selectedConversation).unread;
    }).toBe('0');
    assert.deepEqual(new Set(await members.allTextContents()), new Set(['Collector', 'Alice', 'New', 'Bob', '<img>']));
    assert.equal(await panel.locator('img').count(), 0, 'Nickname interpreted as HTML');
    await irc(':Bob!u@h NICK Bobby', ':op!u@h KICK #send Alice :bye', ':New!u@h QUIT :bye');
    await expect(count).toHaveText('(3)');
    assert.deepEqual(new Set(await members.allTextContents()), new Set(['Collector', 'Bobby', '<img>']));

    await irc(':Collector!u@h PART #send', ':Collector!u@h JOIN #send');
    await names(Array.from({length: 1500}, (_, i) => 'Member' + i));
    await expect(count).toHaveText('(1501)');
    // A busy channel must publish every completed snapshot, even when a newer
    // revision arrives while one page is held on the native Chrome socket.
    await page.evaluate(() => {
        window.rosterPublications = [];
        document.addEventListener('sudagureum:roster', event => window.rosterPublications.push(event.detail?.count ?? null));
    });
    const held = await holdSocketFrame(page, 'members.page');
    await irc(':Busy!u@h JOIN #send');
    await held.ready();
    await expect(count).toHaveText('(1501)');
    await irc(':Busier!u@h JOIN #send');
    await fixture('messages', 'chat during browser roster pages');
    await expect(text(page, 'chat during browser roster pages')).toBeVisible();
    await expect(count).toHaveText('(1501)');
    assert.equal(await page.evaluate(() => window.SudaRoster.current), false);
    await held.release();
    await expect(count).toHaveText('(1503)');
    const publications = await page.evaluate(() => window.rosterPublications);
    assert.ok(publications.includes('1502') && publications.includes('1503'), JSON.stringify(publications));
    assert.ok(!publications.includes(null), 'Same-membership refresh cleared complete roster');

    const lost = await holdSocketFrame(page, 'members.page');
    await irc(':Another!u@h JOIN #send');
    await lost.ready();
    await irc(':op!u@h KICK #send Collector :bye');
    await expect(count).toHaveText('');
    await expect(members).toHaveCount(0);
    await lost.release();
    await irc(':Collector!u@h JOIN #send');
    await names(['Replacement']);
    await expect(count).toHaveText('(2)');
    await expect(members).toHaveText(['Collector', 'Replacement']);

    // Pause off-DOM rendering after its first bounded batch, then coalesce a
    // leave/rejoin into the same joined conversation state. Scope counters in
    // members.changed must cancel the old fragment before it can be published.
    await page.evaluate(() => {
        const native = window.setTimeout;
        window.setTimeout = (callback, delay, ...args) => {
            if (delay === 0 && window.pauseRosterRender) {
                window.resumeRosterRender = () => native(callback, 0, ...args);
                return 0;
            }
            return native(callback, delay, ...args);
        };
        window.pauseRosterRender = true;
    });
    await irc(':Collector!u@h PART #send', ':Collector!u@h JOIN #send');
    await names(Array.from({length: 1500}, (_, i) => 'RetiredRender' + i));
    await page.waitForFunction(() => !!window.resumeRosterRender);
    await irc(':Collector!u@h PART #send', ':Collector!u@h JOIN #send');
    await names(['Replacement']);
    await page.evaluate(() => { window.pauseRosterRender = false; window.resumeRosterRender(); });
    await expect(count).toHaveText('(2)');
    await expect(members).toHaveText(['Collector', 'Replacement']);
    assert.equal(await page.locator('[data-nickname^="RetiredRender"]').count(), 0);

    // Lose availability without changing membership while an old ready fragment
    // is still rendering. Its availability generation must retire that fragment.
    await page.evaluate(() => { window.pauseRosterRender = true; window.resumeRosterRender = null; });
    await irc(':ForOverflow!u@h JOIN #send');
    await page.waitForFunction(() => !!window.resumeRosterRender);
    // Replay the server's availability-loss scope at the browser boundary; the
    // IRC/WSS suite separately exercises real resource overflow. Stop further
    // fetching as an older server would, so no synthetic scope reaches storage.
    await page.evaluate(() => {
        const snapshot = window.SudaRoster.snapshot;
        window.socketProbe.errors['members.open'] = ['unknown_operation'];
        window.socketProbe.connections.at(-1).dispatchEvent(new MessageEvent('message', {data: JSON.stringify({
            type: 'event', event: 'members.changed', data: {server: snapshot.server, channel: snapshot.channel,
                generation: snapshot.generation, membership: snapshot.membership, mapping_generation: snapshot.mapping_generation,
                availability_generation: String(BigInt(snapshot.availability_generation) + 1n), revision: String(BigInt(snapshot.revision) + 100n)}
        })}));
    });
    await expect(count).toHaveText('');
    await page.evaluate(() => { window.pauseRosterRender = false; window.resumeRosterRender(); });
    await expect(panel).toHaveAttribute('data-state', 'unavailable');
    await expect(members).toHaveCount(0);
    await page.reload();
    await expect(count).toHaveText('(3)');
    await irc(':ForOverflow!u@h PART #send');
    await expect(count).toHaveText('(2)');

    await irc(':local 005 Collector CASEMAPPING=ascii :supported', ':[Nick]!u@h JOIN #send', ':{Nick}!u@h JOIN #send');
    await expect(count).toHaveText('(4)');
    await page.evaluate(() => window.socketProbe.connections.at(-1).close());
    await expect(count).toHaveText('');
    await expect(count).toHaveText('(4)');
    // Three transient failures stop retrying until new input arrives.
    await page.evaluate(() => { window.socketProbe.errors['members.open'] = ['unavailable', 'unavailable', 'unavailable', 'unavailable']; });
    await irc(':Retry!u@h JOIN #send');
    await expect.poll(() => page.evaluate(() => window.socketProbe.errors['members.open']?.length || 0)).toBe(0);
    const requests = await page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'members.open').length);
    await page.waitForTimeout(1200);
    assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'members.open').length), requests);
    await irc(':Recovered!u@h JOIN #send');
    await expect(count).toHaveText('(6)');
    await fixture('disconnect');
    await expect(count).toHaveText('');
    await fixture('rejoin');
    await names(['AfterReconnect']);
    await expect(count).toHaveText('(2)');
    assert.equal(await page.evaluate(() => window.SudaRoster.snapshot.members.some(m => m.nickname === 'Replacement')), false);
    assert.equal(await page.evaluate(() => JSON.stringify({...localStorage, ...sessionStorage}).includes('AfterReconnect')), false,
        'Roster entered browser storage');
    await page.evaluate(() => { window.socketProbe.errors['members.open'] = ['unknown_operation']; });
    await irc(':Unsupported!u@h JOIN #send');
    await expect(count).toHaveText('');
    const unsupportedRequests = await page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'members.open').length);
    await page.waitForTimeout(600);
    assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'members.open').length), unsupportedRequests);
    await page.reload();
    await expect(count).toHaveText('(3)');
    await rolePrefixes(page);
    await nicknameWidthAt280(page);
    await page.locator('#workspace-details > summary').click();
    await page.locator('#leave-channel button').click();
    await expect(page.locator('#members-count')).toHaveText('');
    await expect(page.locator('#members-list li')).toHaveCount(0);
    console.error('PASS Chromium scoped roster lifecycle, text rendering, paging under revisions, stale actions, reconnect and bounded retries');
}

async function rolePrefixes(page) {
    await fixture('irc',
        ':local 366 Collector #send :End',
        ':Collector!u@h PART #send',
        ':local 005 Collector PREFIX=(voY)+@! CHANMODES=beI,k,flj,imnt :supported',
        ':Collector!u@h JOIN #send',
        ':local 353 Collector = #send :Collector @!RolePeer Plain',
        ':local 366 Collector #send :End');
    await expect(page.locator('#members-count')).toHaveText('(3)');
    const member = page.locator('.member-row[data-nickname="RolePeer"]');
    await expect(member.locator('.member-nickname')).toHaveText('RolePeer');
    await expect(member.locator('.member-prefix')).toHaveText('@');
    const membership = await page.locator('#channel-members').getAttribute('data-membership');
    // The advertised v role outranks o, and the custom Y role is the last fallback.
    for (const [change, prefix] of [['+v', '+'], ['-v', '@'], ['-o', '!'], ['-Y', '']]) {
        await fixture('irc', ':Oper!p@local MODE #send ' + change + ' RolePeer');
        await expect(member.locator('.member-prefix')).toHaveText(prefix);
        await expect(member.locator('.member-nickname')).toHaveText('RolePeer');
        await expect(page.locator('#members-count')).toHaveText('(3)');
        assert.equal(await page.locator('#channel-members').getAttribute('data-membership'), membership);
    }
    await page.reload();
    await expect(member.locator('.member-prefix')).toHaveText('');
    await expect(member.locator('.member-nickname')).toHaveText('RolePeer');
    await expect(page.locator('#members-count')).toHaveText('(3)');
    console.error('PASS Chromium role promotion, fallback and removal with stable nick/count');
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
        await expect(page.locator('h1')).toHaveCSS('color', process.argv[4]);
        if (mode.startsWith('actions-')) {
            const flows = require('./channel_controls_browser.cjs');
            await expect(page.locator('#channel-members')).toHaveAttribute('data-state', 'ready');
            const second = await context.newPage(); await second.goto(page.url());
            await expect(second.locator('#topic-text')).toHaveText(await page.locator('#topic-text').textContent());
            const selected = {'actions-topic': 'topicUI', 'actions-role': 'roleUI', 'actions-invite': 'inviteUI',
                'actions-kick': 'kickUI', 'actions-composer': 'composerChannels', 'actions-stale': 'staleConfirmation'}[mode];
            await flows[selected]({first: page, second, fixture, expect});
            await second.close();
            console.error('PASS Chromium channel controls (' + mode + ')');
            return;
        }
        if (mode === 'roster') { await rosterChecks(page); return; }
        if (mode === 'switched') {
            console.error('PASS Chromium configured web directory switch');
            return;
        }
        if (mode === 'reopened') {
            if (!await text(page, 'A from browser').count()) {
                await page.getByRole('link', {name: 'Earlier messages', exact: true}).click();
            }
            await checkExchange(page);
            assert.deepEqual(await fixture('writes'), []);
        } else {
            if (mode === 'empty') await expect(rows(page)).toHaveCount(0);
            else {
                await page.locator('#workspace-details > summary').click();
                await page.getByRole('link', {name: 'Messages before this interruption'}).first().click();
                await expect(rows(page).last().locator('pre')).toHaveText('prior 014');
                await page.locator('#workspace-details > summary').click();
                await page.getByRole('link', {name: 'Refresh to latest'}).click();
                await expect(rows(page).last().locator('pre')).toHaveText('prior 224');
            }
            await exchange(page);
            if (mode === 'empty') {
                await snapshotRaces(page);
                await failures(page);
                await terminalOutsideRecentHistory(page);
            }
            else {
                await localAttemptInExactContext(page);
                await readAboveLocalAttempts(page);
                await reading(page, false);
                await reading(page, true);
                await catchUp(page);
                await restoreHistory(page);
            }
            await rolePrefixes(page);
            await privacy(page, context);
        }
        assert.deepEqual(polls, [], 'Conversation page issued periodic HTTP update requests');
        console.error('PASS Chromium live history (' + mode + ')');
    } finally {
        await browser.close();
    }
}

main().catch(error => {console.error(error); process.exitCode = 1;}).finally(() => fixtureInput.close());
