'use strict';
const assert = require('node:assert/strict');
const {expect: baseExpect} = require('playwright/test');
const expect = baseExpect.configure({timeout: 15000});

async function completionCases(page, fixture) {
    const draft = page.locator('#draft'), chooser = page.locator('#nickname-completion');
    const options = page.getByRole('option'), send = page.locator('#send');
    let checks = 0;
    const check = async (value, caret, focused = true) => {
        await expect(draft).toHaveValue(value);
        assert.deepEqual(await draft.evaluate(el => [el.selectionStart, el.selectionEnd]), [caret, caret]);
        if (focused) await expect(draft).toBeFocused();
        checks++;
    };
    const enter = async (value, start = value.length, end = start) => {
        await draft.fill(value);
        await draft.evaluate((el, range) => { el.focus(); el.setSelectionRange(...range); }, [start, end]);
    };
    const nativeTab = async (value, caret = value.length) => {
        await enter(value, caret); await draft.press('Tab');
        await expect(send).toBeFocused(); await check(value, caret, false);
        await expect(chooser).toBeHidden();
    };
    const open = async () => {
        await enter('hi Al tail', 5); await draft.press('Tab');
        await expect(chooser).toBeVisible(); await expect(draft).toBeFocused();
        await expect(options).toHaveText(['Alpha', 'Alpine']);
        await expect(draft).toHaveAttribute('aria-expanded', 'true');
        await expect(draft).toHaveAttribute('aria-activedescendant', 'nickname-option-0');
    };
    await fixture.ready();
    await expect(send).toBeEnabled();

    await enter('hello bE tail', 8); await draft.press('Tab');
    await check('hello Beta tail', 10);
    await expect(chooser).toBeHidden();
    const savedDraft = () => page.evaluate(() => JSON.parse(sessionStorage.getItem(
        (() => { const form = document.getElementById('composer'); return 'SudaGureumDraft:0.9:' + JSON.stringify([form.dataset.account, form.dataset.server, form.dataset.kind, form.elements.conversation.value]); })())));
    const completedRevision = (await savedDraft()).revision;
    await draft.press('Tab'); await expect(send).toBeFocused(); await check('hello Beta tail', 10, false);
    assert.equal((await savedDraft()).revision, completedRevision, 'Second Tab emitted a no-op input');
    await enter('Beta');
    const exactRevision = (await savedDraft()).revision;
    await draft.press('Tab'); await expect(send).toBeFocused(); await check('Beta', 4, false);
    assert.equal((await savedDraft()).revision, exactRevision, 'Exact nickname emitted a no-op input');
    // UTF-16 offsets must preserve emoji and text on both sides of the fragment.
    const before = '🌥️ hello ', suffix = ' later';
    await enter(before + '한' + suffix, before.length + 1); await draft.press('Tab');
    await check(before + '한별' + suffix, before.length + 2);

    await open(); await draft.press('Enter'); await check('hi Alpha tail', 8);
    await expect(chooser).toBeHidden();
    await open(); await draft.press('ArrowDown');
    await expect(options.nth(1)).toHaveAttribute('aria-selected', 'true');
    await expect(draft).toHaveAttribute('aria-activedescendant', 'nickname-option-1');
    await draft.press('Enter'); await check('hi Alpine tail', 9);
    await open(); await draft.press('ArrowUp'); await draft.press('Enter'); await check('hi Alpine tail', 9);
    await open(); await draft.press('ArrowDown'); await draft.press('ArrowUp');
    await draft.press('Enter'); await check('hi Alpha tail', 8);
    await open(); await draft.press('Escape'); await expect(chooser).toBeHidden(); await check('hi Al tail', 5);
    await expect(draft).toHaveAttribute('aria-expanded', 'false');
    await expect(draft).not.toHaveAttribute('aria-activedescendant', /.+/);
    await open(); await draft.press('Tab'); await expect(send).toBeFocused(); await check('hi Al tail', 5, false);
    await expect(chooser).toBeHidden();

    // Shift+Tab must follow the same native focus order with and without a chooser.
    await enter('not-a-member'); await draft.press('Shift+Tab');
    const previous = await page.evaluate(() => document.activeElement.outerHTML);
    await open(); await draft.press('Shift+Tab');
    assert.equal(await page.evaluate(() => document.activeElement.outerHTML), previous);
    await expect(chooser).toBeHidden(); await check('hi Al tail', 5, false);
    await enter('Al'); await draft.press('Shift+Tab');
    assert.equal(await page.evaluate(() => document.activeElement.outerHTML), previous);
    await expect(chooser).toBeHidden();

    await nativeTab('no-such-member');
    await nativeTab('hello ', 6);
    await nativeTab('hello Alpha tail', 8); // Inside an existing nickname.
    await enter('Al tail', 0, 2); await draft.press('Tab');
    await expect(send).toBeFocused(); await expect(draft).toHaveValue('Al tail'); await expect(chooser).toBeHidden();
    await open(); await draft.press('ArrowLeft'); await expect(chooser).toBeHidden(); await check('hi Al tail', 4);
    await open(); await draft.press('x'); await expect(chooser).toBeHidden(); await check('hi Alx tail', 6);
    await open(); await draft.blur(); await expect(chooser).toBeHidden(); await check('hi Al tail', 5, false);

    // No completion handler may consume composition keys or the legacy 229 event.
    await enter('Be');
    await draft.dispatchEvent('compositionstart'); await draft.press('Tab');
    await expect(send).toBeFocused(); await check('Be', 2, false);
    await draft.dispatchEvent('compositionend');
    for (const flags of [{isComposing: true}, {keyCode: 229}]) {
        await enter('Be');
        const untouched = await draft.evaluate((el, flags) => el.dispatchEvent(new KeyboardEvent('keydown',
            {key: 'Tab', bubbles: true, cancelable: true, ...flags})), flags);
        assert.equal(untouched, true); await check('Be', 2);
    }
    await open(); await draft.dispatchEvent('compositionstart'); await expect(chooser).toBeHidden();
    await draft.dispatchEvent('compositionend'); await check('hi Al tail', 5);

    // Match the IRC worker's ASCII-only case folding and both strict aliases.
    for (const mapping of ['ascii', 'rfc1459-strict', 'strict-rfc1459', 'rfc1459', 'unknown']) {
        await fixture.mapping(mapping);
        if (mapping === 'ascii' || mapping === 'unknown') await nativeTab('{ni');
        else { await enter('{ni'); await draft.press('Tab'); await check('[Nick]^', 7); }
        if (mapping === 'rfc1459') { await enter('Rfc~'); await draft.press('Tab'); await check('Rfc^', 4); }
        else await nativeTab('Rfc~');
        if (mapping === 'unknown') await nativeTab('be');
        else { await enter('be'); await draft.press('Tab'); await check('Beta', 4); }
    }
    await fixture.mapping('rfc1459');

    // A rename, departure, replacement or stale notice invalidates the original choices.
    await open(); await fixture.depart(); await expect(chooser).toBeHidden(); await check('hi Al tail', 5);
    await draft.press('Tab'); await expect(send).toBeFocused(); await check('hi Al tail', 5, false);
    await draft.focus(); await draft.press('Tab'); await check('hi Alpha tail', 8);
    await fixture.restore();
    await open(); await fixture.rename(); await expect(chooser).toBeHidden(); await check('hi Al tail', 5);
    await fixture.restore();
    await open(); await fixture.replace(); await expect(chooser).toBeHidden(); await check('hi Al tail', 5);
    await draft.press('Shift'); await draft.press('Enter'); await check('hi Al tail', 5);
    assert.equal(await fixture.sends(), 0, 'An invalidated completion fell through to submission');
    await open(); await fixture.replace(); await expect(chooser).toBeHidden();
    await draft.press('Tab'); await expect(send).toBeFocused(); await check('hi Al tail', 5, false);
    await open();
    try {
        await page.keyboard.down('Enter'); await check('hi Alpha tail', 8);
        await page.keyboard.down('Enter'); await page.keyboard.down('Enter');
        await check('hi Alpha tail', 8);
        assert.equal(await fixture.sends(), 0, 'Repeated completion Enter submitted the draft');
    } finally { await page.keyboard.up('Enter'); }
    // A focused Chromium IME composition must retain the draft and native Tab navigation.
    const ime = await page.context().newCDPSession(page);
    try {
        await enter('B');
        await ime.send('Input.imeSetComposition', {text: 'e', selectionStart: 1, selectionEnd: 1});
        await expect(draft).toHaveValue('Be');
        await draft.press('Tab'); await expect(send).toBeFocused();
        await expect(draft).toHaveValue('Be'); assert.equal((await savedDraft()).draft, 'Be');
    } finally { await ime.detach(); }

    // Completion emits input once, so it follows revision tracking and existing draft persistence.
    await enter('reply Be after', 8);
    const stored = savedDraft;
    const revision = (await stored()).revision;
    await draft.press('Tab'); await check('reply Beta after', 10);
    const saved = await stored();
    assert.equal(saved.draft, 'reply Beta after'); assert.equal(saved.revision, revision + 1);
    assert.equal(saved.pending, null);
    await fixture.reconnect(); await expect(draft).toHaveValue(saved.draft);
    await page.reload(); await fixture.ready(); await expect(draft).toHaveValue(saved.draft);
    assert.equal((await stored()).pending, null);
    assert.equal(await page.locator('#nickname-options [role="option"]').count(), 0);
    assert.equal(await fixture.sends(), 0, 'Completion submitted a message');
    return checks;
}

module.exports = {completionCases};

// The same assertions run on the native browser page after workspace handoff.
if (require.main === module) {
    const readline = require('node:readline');
    const {chromium} = require('playwright');
    const {watchSocket} = require('./hold_socket.cjs');
    const lines = readline.createInterface({input: process.stdin});
    const input = lines[Symbol.asyncIterator]();
    const fixture = async (name, ...args) => {
        process.stdout.write(JSON.stringify([name, ...args]) + '\n');
        const result = await input.next(); assert.ok(!result.done, 'IRC fixture stopped');
        return JSON.parse(result.value);
    };
    (async () => {
        const browser = await chromium.launch({channel: process.argv[2] || 'chrome'});
        try {
            const page = await browser.newPage({ignoreHTTPSErrors: true});
            const errors = [];
            page.on('pageerror', error => errors.push(error.message));
            await watchSocket(page);
            await page.goto('https://localhost:44444/history');
            await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
            await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
            await page.getByRole('button', {name: 'Sign in'}).click();
            const ready = () => expect.poll(() => page.evaluate(() => window.SudaRoster?.current)).toBe(true);
            const change = async (name, ...args) => {
                const revision = await page.evaluate(() => window.SudaRoster.snapshot.revision);
                await fixture(name, ...args);
                await expect.poll(() => page.evaluate(() => window.SudaRoster?.snapshot?.revision)).not.toBe(revision);
                await ready();
            };
            const count = await completionCases(page, {
                ready, mapping: mapping => change('mapping', mapping),
                depart: () => change('depart'), restore: () => change('restore'),
                rename: () => change('rename'), replace: () => change('replace'),
                sends: () => fixture('sends'),
                reconnect: async () => {
                    await page.evaluate(() => {
                        window.socketProbe.outage = true;
                        window.socketProbe.connections.at(-1).close();
                    });
                    await expect.poll(() => page.evaluate(() => window.SudaRoster.snapshot)).toBe(null);
                    await page.evaluate(() => { window.socketProbe.outage = false; });
                    await ready();
                }
            });
            assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'submission.send').length), 0);
            assert.deepEqual(errors, []);
            process.stderr.write('PASS: ' + count + ' completion value/caret checks, native IME composition and zero IRC sends\n');
            // Explicit dismissal and ordinary editing restore intentional Enter submission.
            const draft = page.locator('#draft');
            await draft.fill('Al'); await draft.press('Tab');
            if (process.env.SUDA_TEST_ARTIFACTS) {
                const fs = require('node:fs'), path = require('node:path');
                fs.mkdirSync(process.env.SUDA_TEST_ARTIFACTS, {recursive: true});
                await page.screenshot({path: path.join(process.env.SUDA_TEST_ARTIFACTS, 'native-chooser.png'), fullPage: true});
                fs.writeFileSync(path.join(process.env.SUDA_TEST_ARTIFACTS, 'native-accessibility.txt'), await page.locator('#composer').ariaSnapshot());
            }
            await draft.press('Escape'); await draft.press('Enter');
            await expect(draft).toHaveValue('');
            assert.equal(await fixture('receipt', 'Al'), 1);
            await draft.fill('Al'); await draft.press('Tab');
            await change('replace'); await expect(page.locator('#nickname-completion')).toBeHidden();
            await draft.press('x'); await draft.press('Enter');
            await expect(draft).toHaveValue('');
            assert.equal(await fixture('receipt', 'Alx'), 1);
            assert.equal(await fixture('sends'), 2);
            assert.deepEqual(errors, []);
            process.stderr.write('PASS: ordinary Enter submission after explicit dismissal or editing remains available\n');
        } finally { lines.close(); await browser.close(); }
    })().catch(error => { console.error(error); lines.close(); process.exitCode = 1; });
}
