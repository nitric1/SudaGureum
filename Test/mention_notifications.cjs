const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket, holdSocketFrame} = require('./hold_socket.cjs');

async function run() {
    const [channel, first, second, older] = process.argv.slice(2), origin = 'https://localhost:44444';
    const input = readline.createInterface({input: process.stdin}), replies = input[Symbol.asyncIterator]();
    const send = async (network, prefix, count = 1, acknowledge = false) => {
        console.log(JSON.stringify({send: network, prefix, count, acknowledge}));
        return JSON.parse((await replies.next()).value);
    };
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true, permissions: ['notifications']});
        const notifications = [], requests = [], errors = [];
        await context.exposeBinding('recordNotification', ({page}, value) => notifications.push({...value, page}));
        await context.exposeBinding('recordPermission', (_, value) => requests.push(value));
        await context.addInitScript(() => {
            const Native = window.Notification;
            window.notificationProbe = {objects: [], forcePrompt: false};
            // Keep Chrome's actual API calls. Only steer the permission getter once to exercise the gesture path.
            window.Notification = class extends Native {
                static get permission() {
                    if (window.notificationProbe.forcePrompt) { window.notificationProbe.forcePrompt = false; return 'default'; }
                    return Native.permission;
                }
                static requestPermission() {
                    window.recordPermission({active: navigator.userActivation.isActive});
                    return Native.requestPermission();
                }
                constructor(title, options) {
                    super(title, options);
                    window.notificationProbe.objects.push(this);
                    window.recordNotification({title, ...options});
                }
            };
        });
        const open = async path => {
            const page = await context.newPage();
            page.on('pageerror', error => errors.push(error.message));
            await watchSocket(page);
            await page.goto(origin + path);
            return page;
        };
        const ready = async page => {
            const preferences = page.locator('#workspace-preferences');
            if (await preferences.count()) {
                await preferences.locator('summary').focus();
                await page.keyboard.press('Enter');
                await expect(preferences).toHaveAttribute('open', '');
                await expect(preferences.locator('#mention-notifications')).toHaveCount(1);
                await expect(page.locator('#notification-toggle')).toBeVisible();
            }
            await readySocket(page, 'account.open');
            await expect(page.locator('#notification-toggle')).toBeEnabled();
        };
        const login = async page => {
            await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
            await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
            await page.getByRole('button', {name: 'Sign in', exact: true}).click();
        };
        const a = await open('/mentions'); await login(a);
        await a.goto(origin + '/history?conversation=' + first); await ready(a);
        const b = await open('/mentions?before=' + older); await ready(b);
        assert.equal(notifications.length, 0, 'Opening historic mentions requested a notification');
        assert.equal(requests.length, 0, 'Loading a page requested permission');
        const beforeFocus = (await send(0, 'older-focus-baseline', 2)).at(-1);
        await a.goto(origin + '/history?conversation=' + first + '&before=' + beforeFocus); await ready(a);
        const baseline = await holdSocketFrame(b, 'mentions.since');
        await b.evaluate(() => { window.notificationProbe.forcePrompt = true; });
        await b.locator('#notification-toggle').click();
        await baseline.ready();
        await a.getByRole('button', {name: 'Enable mention notifications'}).click();
        const workLock = await (await a.waitForFunction(async () =>
            (await navigator.locks.query()).pending.find(lock => lock.name.endsWith(':work'))?.name)).jsonValue();
        await baseline.release();
        await a.evaluate(name => navigator.locks.request(name, () => {}), workLock);
        await expect(a.locator('#notification-toggle')).toHaveText('Disable mention notifications');
        await expect(b.locator('#notification-toggle')).toHaveText('Disable mention notifications');
        await expect.poll(() => requests.length).toBe(1);
        assert.equal(requests[0].active, true, 'Permission was requested without the explicit gesture');
        assert.equal(notifications.length, 0, 'Enabling announced historic rows');

        await a.bringToFront();
        await expect.poll(() => a.evaluate(() => document.hasFocus())).toBe(true);
        await expect.poll(() => a.evaluate(async () => (await navigator.locks.query()).held.filter(lock => lock.name.includes(':focus:')).length)).toBe(1);
        await send(0, 'focused-suppressed');
        await expect(a.locator('#new-messages')).toHaveText('New messages (1)');
        const focusedUnread = await b.evaluate(() => fetch('/mentions', {cache: 'no-store'}).then(response => response.text()));
        assert.ok(focusedUnread.includes('focused-suppressed'),
            'Focus suppression was tested only after a live-end read had already cleared the mention');
        await a.evaluate(() => {
            window.socketProbe.outage = true;
            window.socketProbe.connections.at(-1).close();
        });
        await expect(a.locator('#live-status')).toContainText('Reconnecting');
        const [whileFocused] = await send(0, 'focused-during-outage');
        await expect.poll(() => b.evaluate(() => window.socketProbe.latest['mentions.since']?.data.through)).toBe(whileFocused);
        await send(1, 'same-name-other-network');
        await expect.poll(() => notifications.length).toBe(1);
        assert.match(notifications[0].body, /same-name-other-network/);
        await a.evaluate(() => { window.socketProbe.outage = false; window.dispatchEvent(new Event('online')); });
        await expect(a.locator('#new-messages')).toHaveText('New messages (2)');
        const target = notifications[0], targetMessage = target.tag.split(':').at(-1);
        assert.ok(BigInt(targetMessage) > 2n ** 53n, 'Fixture did not exercise lossless IDs');
        await target.page.evaluate(tag => {
            window.notificationProbe.objects.find(notification => notification.tag === tag).dispatchEvent(new Event('click'));
        }, target.tag);
        await expect(target.page).toHaveURL(origin + '/history?conversation=' + second + '&message=' + targetMessage + '#message-' + targetMessage);
        await expect(target.page.locator('tr:target')).toContainText('same-name-other-network');

        const left = target.page === a ? b : a;
        await target.page.close();
        await left.goto(origin + '/mentions?before=' + older); await ready(left);
        await send(1, 'handover');
        await expect.poll(() => notifications.length).toBe(2);
        const other = await open('/mentions?before=' + older); await ready(other);
        const active = [left, other];
        const outage = async enabled => {
            for (const page of active) await page.evaluate(value => {
                window.socketProbe.outage = value;
                if (value) window.socketProbe.connections.at(-1).close();
                else window.dispatchEvent(new Event('online'));
            }, enabled);
        };
        await outage(true);
        const ids = await send(1, 'reconnect-burst', 135);
        assert.equal(notifications.length, 2, 'Disconnected sockets displayed private notifications');
        await outage(false);
        await expect.poll(() => notifications.length, {timeout: 45000}).toBe(137);
        assert.deepEqual(notifications.slice(2).map(value => value.tag.split(':').at(-1)).sort((x,y) => BigInt(x) < BigInt(y) ? -1 : 1), ids);
        await outage(true); await outage(false);
        await expect(left.locator('#web-status')).toHaveText('Live updates are connected.');
        await expect(other.locator('#web-status')).toHaveText('Live updates are connected.');
        assert.equal(notifications.length, 137, 'Reconnect replayed notification claims');

        await outage(true);
        const acknowledged = await send(1, 'acknowledged-during-reconnect', 1, true);
        await outage(false);
        await expect.poll(() => notifications.length).toBe(138);
        assert.equal(notifications.at(-1).tag.split(':').at(-1), acknowledged[0],
            'An independent read incorrectly suppressed a new mention without a focused conversation');

        await left.goto(origin + '/mentions'); await ready(left);
        await left.locator('#notification-toggle').click();
        await expect(other.locator('#notification-toggle')).toHaveText('Enable mention notifications');
        await send(1, 'disabled');
        await expect(left.locator('#mention-list')).toContainText('disabled');
        assert.equal(notifications.length, 138, 'Disabled notifications invoked the native API');
        await left.locator('#notification-toggle').click();
        await expect(left.locator('#notification-toggle')).toHaveText('Disable mention notifications');
        await context.clearPermissions();
        await expect(left.locator('#notification-toggle')).toHaveText('Enable mention notifications');
        await context.grantPermissions([], {origin});
        assert.equal(await left.evaluate(() => Notification.permission), 'denied');
        await left.locator('#notification-toggle').click();
        await expect(left.locator('#notification-toggle')).toHaveText('Enable mention notifications');
        await expect(left.locator('#notification-status')).toContainText('Unread mentions');
        await send(1, 'denied');
        await expect(left.locator('#mention-list')).toContainText('denied');
        assert.equal(notifications.length, 138, 'Denied permission displayed a notification');
        await context.grantPermissions(['notifications'], {origin});
        await left.locator('#notification-toggle').click();
        await expect(left.locator('#notification-toggle')).toHaveText('Disable mention notifications');
        await Promise.all(active.map(page => page.close()));
        await send(1, 'all-closed', 3);
        // Simultaneous fresh tabs must elect one baseline, then receive future messages once.
        const reopened = await Promise.all([open('/mentions'), open('/mentions?before=' + older)]);
        await Promise.all(reopened.map(ready));
        assert.equal(notifications.length, 138, 'All-tabs-reopened announced collected history');
        await expect(reopened[0].locator('#mention-list')).toContainText('all-closed');
        await send(1, 'after-reopen');
        await expect.poll(() => notifications.length).toBe(139);
        await reopened[0].getByRole('button', {name: 'Sign out'}).click();
        await expect(reopened[1].locator('#web-status')).toHaveText('Session expired. Sign in again to continue.');
        await send(1, 'revoked-session');
        assert.equal(notifications.length, 139, 'Revoked session displayed private data');
        await reopened[0].goto(origin + '/mentions'); await login(reopened[0]);
        await reopened[0].goto(origin + '/mentions'); await ready(reopened[0]);
        await expect(reopened[0].locator('#mention-list')).toContainText('revoked-session');
        assert.equal(notifications.length, 139, 'Signing in again replayed a historical notification');
        const unavailable = await context.newPage();
        await unavailable.addInitScript(() => { window.Notification = undefined; });
        await unavailable.goto(origin + '/mentions');
        await expect(unavailable.locator('#notification-status')).toHaveText('Browser notifications are unavailable. Use Unread mentions.');
        await expect(unavailable.locator('#mention-list')).toContainText('revoked-session');
        assert.deepEqual(errors, []);
        console.log('PASS: native API/gesture, exact HTTPS click, real focus, two-server suppression, atomic handover, paged reconnect, disabled/denied/revoked and closed-tab baseline');
    } finally { input.close(); await browser.close(); }
}
run().catch(error => { console.error(error); process.exitCode = 1; });
