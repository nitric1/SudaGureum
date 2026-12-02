const assert = require('node:assert/strict');
const {createInterface} = require('node:readline');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');

const origin = 'https://localhost:44444';
const replies = createInterface({input: process.stdin});
const input = replies[Symbol.asyncIterator]();

async function fixture(command) {
    console.log(command);
    assert.equal((await input.next()).value, 'ok', command);
}

async function signIn(page) {
    await page.goto(origin + '/login');
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in'}).click();
}

async function run() {
    const [browserChannel, channel] = process.argv.slice(2);
    const browser = await chromium.launch({channel: browserChannel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const reader = await context.newPage();
        await watchSocket(reader);
        await signIn(reader);
        await reader.goto(origin + '/channels');
        await reader.getByRole('link', {name: / \/ #send$/}).click();
        const bookmark = reader.url();
        await reader.locator('#draft').fill('send before rename');
        await readySocket(reader);
        await reader.locator('#send').click();
        await expect.poll(() => reader.evaluate(() => window.socketProbe.requests.some(r => r.op === 'submission.send'))).toBe(true);
        const id = await reader.evaluate(() => window.socketProbe.requests.find(r => r.op === 'submission.send').params.id);
        const outcome = async () => (await context.request.get(origin + '/submission?conversation=' + channel + '&id=' + id)).json();
        const position = async () => {
            const snapshot = await (await context.request.get(origin + '/unread')).json();
            return snapshot.conversations.find(row => row.conversation === channel).read_position;
        };
        await expect.poll(async () => (await outcome()).feedback_pending).toBe(true);
        await reader.locator('#draft').fill('next reply');
        const control = await context.newPage();
        await control.goto(origin + '/servers');
        await control.getByLabel('Display name', {exact: true}).first().fill('Renamed network');
        await control.getByRole('button', {name: 'Save name'}).click();
        await reader.bringToFront();
        await expect(reader.locator('.workspace-title')).toHaveText('#send');
        await expect(reader.locator('.workspace-context')).toContainText('Renamed network');
        expect((await outcome()).feedback_pending).toBe(true);
        await fixture('release feedback');
        await expect.poll(async () => (await outcome()).feedback_pending).toBe(false);
        const result = await outcome();
        expect(result.state).toBe('sent');
        expect(result.archive_id).toMatch(/^[1-9][0-9]*$/);
        await reader.evaluate(() => document.getElementById('history-log').scrollTo(0, document.getElementById('history-log').scrollHeight));
        await expect.poll(position).toBe(result.archive_id);
        await expect(reader.locator('#draft')).toHaveValue('next reply');
        await fixture('restart');
        await signIn(reader);
        expect(await position()).toBe(result.archive_id);
        await reader.goto(bookmark);
        await expect(reader.locator('.workspace-title')).toHaveText('#send');
        await expect(reader.locator('.workspace-context')).toContainText('Renamed network');
        await expect(reader.locator('#draft')).toHaveValue('next reply');
        await expect(reader.locator('#message-' + result.archive_id)).toContainText('send before rename');
        expect(await outcome()).toMatchObject({state: 'sent', archive_id: result.archive_id, feedback_pending: false});
        console.error('PASS: the original tab retains its draft, bookmark, read position and settled send after restart');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => replies.close());
