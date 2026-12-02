const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout:15000});

async function drawerCases(page) {
    const nav = page.locator('#workspace-navigation'), members = page.locator('#workspace-roster');
    const navToggle = page.locator('#workspace-nav-toggle'), membersToggle = page.locator('#workspace-members-toggle');
    const log = page.locator('#history-log'), draft = page.locator('#draft');
    await draft.fill('preserved mobile draft');
    await expect(navToggle).toBeHidden(); await expect(membersToggle).toHaveAttribute('aria-expanded', 'true');
    await membersToggle.click(); await expect(members).toBeHidden(); await expect(membersToggle).toHaveAttribute('aria-expanded', 'false');
    await membersToggle.click(); await expect(members).toBeVisible();
    await page.setViewportSize({width:761, height:800}); await expect(navToggle).toBeHidden();
    await page.setViewportSize({width:760, height:800});
    await expect(navToggle).toBeVisible(); await expect(nav).toBeHidden(); await expect(members).toBeHidden();
    await expect(draft).toBeVisible();
    await navToggle.focus(); await page.keyboard.press('Enter');
    await expect(nav).toHaveAttribute('aria-modal', 'true'); await expect(navToggle).toHaveAttribute('aria-expanded', 'true');
    await expect(page.locator('#workspace-navigation-close')).toBeFocused();
    assert.equal(await page.evaluate(() => document.getElementById('workspace-main').inert), true);
    // Test against browser-computed tabbables, including the sign-out form.
    await nav.evaluate(panel => {
        const nodes = [...panel.querySelectorAll('a[href],button,input,summary,[tabindex]')]
            .filter(node => !node.disabled && node.tabIndex >= 0 && node.getClientRects().length);
        nodes.at(-1).focus();
    });
    await page.keyboard.press('Tab'); await expect(page.locator('#workspace-navigation-close')).toBeFocused();
    await page.keyboard.press('Shift+Tab');
    assert.equal(await nav.evaluate(panel => {
        const nodes = [...panel.querySelectorAll('a[href],button,input,summary,[tabindex]')]
            .filter(node => !node.disabled && node.tabIndex >= 0 && node.getClientRects().length);
        return document.activeElement === nodes.at(-1);
    }), true);
    await page.keyboard.press('Escape'); await expect(navToggle).toBeFocused(); await expect(nav).toBeHidden();
    assert.equal(await page.evaluate(() => document.getElementById('workspace-main').inert), false);
    await navToggle.click(); await page.locator('#workspace-navigation-close').click(); await expect(navToggle).toBeFocused();
    await navToggle.click(); await page.mouse.click(750, 400); await expect(nav).toBeHidden(); await expect(navToggle).toBeFocused();
    await membersToggle.click(); await expect(members).toBeVisible(); await expect(nav).toBeHidden();
    await expect(page.locator('#workspace-roster-close')).toBeFocused();
    await page.keyboard.press('Escape'); await expect(membersToggle).toBeFocused();
    await page.locator('#workspace-details > summary').click();
    await log.click({position:{x:10,y:10}}); await expect(page.locator('#workspace-details')).not.toHaveAttribute('open', '');
    // The same eligible desktop roster can be collapsed without changing draft or log scroll.
    await navToggle.click(); await page.setViewportSize({width:761, height:800});
    await expect(navToggle).toBeHidden(); await expect(nav).not.toHaveAttribute('aria-modal', 'true');
    assert.equal(await page.evaluate(() => !!document.activeElement.closest('[hidden],[inert]')), false);
    assert.equal(await page.evaluate(() => document.body.dataset.historyCovered), undefined);
    await page.setViewportSize({width:390, height:720});
    const rows = log.locator('tbody tr');
    await rows.nth(25).evaluate(node => node.scrollIntoView({block:'center'}));
    const top = await log.evaluate(node => node.scrollTop);
    await navToggle.click(); await page.setViewportSize({width:390, height:500});
    await expect(page.locator('#workspace-navigation-close')).toBeFocused();
    await page.keyboard.press('Escape');
    assert.ok(Math.abs(await log.evaluate(node => node.scrollTop) - top) < 2, 'Drawer/keyboard resize lost the scrolled passage');
    await expect(draft).toHaveValue('preserved mobile draft');
    assert.equal(await page.evaluate(() => document.documentElement.scrollWidth > innerWidth), false);
    // A 390x720 browser at 150% zoom has a 260x480 CSS layout viewport.
    await page.setViewportSize({width:260,height:480});
    await expect(draft).toBeVisible(); await expect(navToggle).toBeVisible();
    assert.equal(await page.evaluate(() => document.documentElement.scrollWidth > innerWidth),false);
    await navToggle.click(); await expect(page.locator('#workspace-navigation-close')).toBeFocused();
    assert.equal(await nav.evaluate(node => node.getBoundingClientRect().right <= innerWidth),true);
    await page.keyboard.press('Escape'); await expect(navToggle).toBeFocused();
    await membersToggle.click(); await expect(page.locator('#workspace-roster-close')).toBeFocused();
    assert.equal(await members.evaluate(node => node.getBoundingClientRect().left >= 0),true);
    await page.keyboard.press('Escape');
    await page.setViewportSize({width:390,height:500});
    // Removing an opener must return focus to another usable control.
    await navToggle.click(); await navToggle.evaluate(node => node.remove()); await page.keyboard.press('Escape');
    await expect(membersToggle).toBeFocused();
    await page.reload();
}

module.exports = {drawerCases};

if (require.main === module) {
    const lines = readline.createInterface({input:process.stdin});
    const input = lines[Symbol.asyncIterator]();
    const fixture = async (...args) => {
        process.stdout.write(JSON.stringify(args) + '\n');
        const next = await input.next(); assert.ok(!next.done); return JSON.parse(next.value);
    };
    (async () => {
        const artifacts = process.env.SUDA_TEST_ARTIFACTS;
        fs.mkdirSync(artifacts, {recursive:true});
        const browser = await chromium.launch({channel:process.argv[2] || 'chrome'});
        try {
            const context = await browser.newContext({ignoreHTTPSErrors:true, viewport:{width:1100,height:800}});
            const page = await context.newPage(), errors = [];
            page.on('pageerror', error => errors.push(error.message));
            await watchSocket(page);
            await page.goto('https://localhost:44444/history');
            await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
            await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
            await page.getByRole('button', {name:'Sign in', exact:true}).click();
            const ready = async () => { await readySocket(page); await expect.poll(() => page.evaluate(() => window.SudaRoster?.current)).toBe(true); };
            await ready();
            await page.screenshot({path:path.join(artifacts,'workspace-desktop-1100.png')});
            await drawerCases(page); await ready();
            const log = page.locator('#history-log');
            const navToggle = page.locator('#workspace-nav-toggle'), membersToggle = page.locator('#workspace-members-toggle');
            const reads = () => page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'conversation.read').length);
            const end = () => log.evaluate(node => { node.scrollTop = node.scrollHeight; });
            await end(); await expect.poll(reads).toBeGreaterThan(0);
            await page.waitForTimeout(200);
            const covered = async (open, close, label) => {
                await end(); await page.waitForTimeout(200);
                await open(); const count = await reads();
                const batch = Array.from({length:12}, (_, i) => label + i);
                await fixture('messages', ...batch);
                await expect(page.getByText(batch.at(-1), {exact:true}).and(page.locator('tbody pre'))).toHaveCount(1);
                await page.waitForTimeout(250); assert.equal(await reads(), count, label + ' advanced a covered read');
                await close(); await expect(page.locator('#new-messages')).toBeVisible();
                await page.locator('#new-messages').click(); await expect.poll(reads).toBeGreaterThan(count);
            };
            await covered(() => navToggle.click(), () => page.keyboard.press('Escape'), 'navigation-covered-');
            await covered(() => membersToggle.click(), () => page.keyboard.press('Escape'), 'members-covered-');
            await covered(() => page.locator('#workspace-details > summary').click(),
                          () => page.keyboard.press('Escape'), 'details-covered-');
            // Stale roster controls retire immediately when only the web transport is lost.
            await membersToggle.click();
            await page.evaluate(() => { window.socketProbe.outage = true; window.socketProbe.connections.at(-1).close(); });
            await expect(membersToggle).toBeHidden(); await expect(page.locator('#workspace-roster')).toBeHidden();
            await expect(navToggle).toBeFocused();
            assert.equal(await page.evaluate(() => document.body.dataset.historyCovered), undefined);
            await page.evaluate(() => { window.socketProbe.outage = false; }); await ready();
            await expect(membersToggle).toBeVisible();
            await membersToggle.click();
            const member = page.locator('.member-row').filter({has:page.getByText('Alpha',{exact:true})});
            const actions = member.getByRole('button',{name:'Actions for Alpha',exact:true});
            await actions.click();
            await member.getByRole('menuitem',{name:'Kick',exact:true}).click();
            const dialog = page.getByRole('dialog',{name:'Confirm kick',exact:true});
            await expect(dialog).toBeVisible();
            await expect(dialog.getByLabel('Reason (optional)',{exact:true})).toBeFocused();
            await page.keyboard.press('Escape'); await expect(dialog).toBeHidden();
            await expect(actions).toBeFocused();
            await expect(page.locator('#workspace-roster')).toHaveAttribute('aria-modal','true');
            assert.equal(await page.evaluate(() => window.socketProbe.requests.some(r => r.op === 'channel.kick')),false);
            await actions.click(); await member.getByRole('menuitem',{name:'Look up Alpha',exact:true}).click();
            await expect(page.locator('#whois-status')).toContainText('Looking up Alpha');
            assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'members.whois').length),1);
            await page.keyboard.press('Escape');
            const draft = page.locator('#draft'); await draft.fill('Co'); await draft.press('Tab');
            await expect(draft).toHaveValue('Collector');
            await draft.fill('preserved mobile draft');
            await page.setViewportSize({width:390,height:720}); await end();
            await page.screenshot({path:path.join(artifacts,'workspace-mobile-390.png')});
            await navToggle.click();
            await page.screenshot({path:path.join(artifacts,'conversations-390.png')});
            await page.keyboard.press('Escape'); await membersToggle.click();
            await page.screenshot({path:path.join(artifacts,'members-390.png')});
            await page.keyboard.press('Escape');
            // Native target links navigate rather than changing a local fixture selection.
            await page.locator('#workspace-details > summary').click();
            await page.locator('#peer-query input[name=nickname]').fill('MobilePeer'); await page.locator('#peer-open').click();
            await expect(page.locator('#composer')).toHaveAttribute('data-kind','peer');
            await expect(page.locator('#workspace-members-toggle')).toHaveCount(0);
            await expect(page.locator('#history-empty')).toBeVisible();
            await page.screenshot({path:path.join(artifacts,'private-empty-390.png')});
            const peerURL = page.url();
            await page.locator('#workspace-nav-toggle').click();
            const target = page.locator('#workspace-navigation a[href*="conversation="]').filter({hasText:'#send'}).first();
            const href = await target.getAttribute('href'); await target.click(); await expect(page).toHaveURL(new URL(href, peerURL).href);
            await ready();
            await page.locator('#workspace-details > summary').click();
            await page.locator('#leave-channel button').click();
            await fixture('part-confirm');
            await expect(page.locator('#composer-notices')).toContainText('You left #send.');
            await expect(page.locator('#workspace-members-toggle')).toBeHidden();
            await page.screenshot({path:path.join(artifacts,'archived-390.png')});
            await page.getByRole('button',{name:'Rejoin channel',exact:true}).click();
            await expect(page.locator('#rejoin-channel input[name=key]')).toBeFocused();
            await page.locator('#rejoin-channel button').click(); await ready();
            assert.equal(await page.evaluate(() => window.socketProbe.connections.filter(s => s.readyState === WebSocket.OPEN).length), 1);
            assert.equal(await page.evaluate(() => window.socketProbe.requests.some(r => /typing/i.test(r.op))), false);
            assert.deepEqual(errors, []);
            process.stderr.write('PASS: real Chrome desktop/mobile controls, focus, stale roster, native links, completion and covered read boundaries\n');
        } finally { lines.close(); await browser.close(); }
    })().catch(error => { console.error(error); lines.close(); process.exitCode=1; });
}
