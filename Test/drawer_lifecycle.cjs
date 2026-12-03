const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket, holdSocketFrame, holdSocketRequest} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout:15000});
const current = page => expect.poll(() => page.evaluate(() => window.SudaRoster?.current)).toBe(true);
const alpha = page => page.locator('.member-row').filter({has:page.getByText('Alpha',{exact:true})}).locator('summary');
const actionCount = page => page.evaluate(() => window.socketProbe.requests.filter(r =>
    ['members.whois','peer.open','peer.msg','channel.role','channel.kick','submission.send'].includes(r.op)).length);

async function submitNames(page, key, text = '/names') {
    const draft = page.locator('#draft'), send = page.locator('#send');
    await draft.fill(text);
    await expect(send).toBeEnabled();
    if (key === 'Enter') await draft.press(key);
    else await send.press(key);
}

async function focusedInside(page, panel) {
    const geometry=await panel.evaluate(node => {
        const focus = document.activeElement, r = focus.getBoundingClientRect(), b = node.getBoundingClientRect();
        const whois = document.getElementById('member-whois');
        const sticky = whois && !whois.hidden && getComputedStyle(whois).position === 'sticky' &&
            document.getElementById('members-list')?.contains(focus) ? whois.getBoundingClientRect().bottom : b.top;
        return {contained:node.contains(focus),focus:{name:focus.getAttribute('aria-label')||focus.textContent,top:r.top,bottom:r.bottom,left:r.left,right:r.right},
            panel:{top:b.top,bottom:b.bottom,left:b.left,right:b.right,scrollTop:node.scrollTop,clientHeight:node.clientHeight,scrollHeight:node.scrollHeight},sticky};
    });
    assert.ok(geometry.contained && geometry.focus.top>=Math.max(geometry.panel.top,geometry.sticky)-1 &&
        geometry.focus.bottom<=geometry.panel.bottom+1 && geometry.focus.left>=geometry.panel.left-1 &&
        geometry.focus.right<=geometry.panel.right+1,JSON.stringify(geometry));
}

async function focusCases(page) {
    await page.setViewportSize({width:390,height:320});
    const log = page.locator('#history-log'), nav = page.locator('#workspace-navigation'), roster = page.locator('#workspace-roster');
    const navToggle = page.locator('#workspace-nav-toggle'), members = page.locator('#workspace-members-toggle');
    await log.evaluate(node => {node.scrollTop=125;});
    await page.waitForTimeout(100);
    const before = await log.evaluate(node => node.scrollTop);
    for (const [trigger,panel,close] of [[navToggle,nav,'#workspace-navigation-close'],[members,roster,'#workspace-roster-close']]) {
        await trigger.click(); await expect(page.locator(close)).toBeFocused();
        assert.equal(await panel.evaluate(node => node.scrollHeight>node.clientHeight),true,'Fixture must have a long drawer');
        await page.keyboard.press('Shift+Tab'); await focusedInside(page,panel);
        assert.equal(await panel.evaluate(node => node.scrollTop>0),true,'Reverse wrap must reveal the final control');
        await page.keyboard.press('Tab'); await expect(page.locator(close)).toBeFocused(); await focusedInside(page,panel);
        assert.equal(await log.evaluate(node => node.scrollTop),before,'Drawer tab wrap moved main history');
        await page.keyboard.press('Escape'); await expect(trigger).toBeFocused();
    }
    await members.click();
    await page.keyboard.press('Shift+Tab');
    const label = await page.locator(':focus').getAttribute('aria-label'); assert.match(label,/Actions for/);
    const opener = roster.getByRole('button',{name:label,exact:true});
    await opener.press('Enter');
    const menu = page.locator('.member-menu[open]');
    await expect(menu).toHaveCount(1);
    await expect(menu.locator('[role=menuitem]:enabled').first()).toBeFocused();
    await page.keyboard.press('Tab'); await focusedInside(page,roster); await expect(menu).toHaveCount(0);
    await opener.press('Space'); await expect(menu).toHaveCount(1);
    await page.keyboard.press('Escape'); await expect(menu).toHaveCount(0);
    await expect(page.getByRole('button',{name:label,exact:true})).toBeFocused();
    await expect(roster).toHaveAttribute('aria-modal','true');
    assert.equal(await log.evaluate(node => node.scrollTop),before);
    await page.keyboard.press('Escape'); await expect(members).toBeFocused(); await expect(roster).toBeHidden();
    await navToggle.click();
    const preferences = page.locator('#workspace-preferences');
    await preferences.locator(':scope > summary').focus(); await preferences.locator(':scope > summary').press('Enter');
    await expect(preferences).toHaveAttribute('open','');
    await page.keyboard.press('Escape'); await expect(preferences).not.toHaveAttribute('open','');
    await expect(nav).toHaveAttribute('aria-modal','true'); await expect(preferences.locator(':scope > summary')).toBeFocused();
    await page.keyboard.press('Escape'); await expect(navToggle).toBeFocused();
    assert.equal(await log.evaluate(node => node.scrollTop),before);
}

async function refreshCases(page, fixture) {
    for (const width of [1100,390]) {
        await page.setViewportSize({width,height:500}); await current(page);
        const mobile=width<=760, panel=page.locator('#workspace-roster'), trigger=page.locator('#workspace-members-toggle');
        if (mobile) await trigger.click();
        const owner=page.getByRole('button',{name:'Actions for Person159',exact:true});
        await owner.focus(); await focusedInside(page,panel);
        const scope=await page.evaluate(() => {
            const s=window.SudaRoster.snapshot;return {generation:s.generation,membership:s.membership,mapping_generation:s.mapping_generation,availability_generation:s.availability_generation};
        });
        const count=await actionCount(page), held=await holdSocketFrame(page,'members.open');
        try {
            await fixture('join','Joined'+width);
            await held.ready();
            assert.equal(await page.evaluate(() => window.SudaRoster.current),false);
            assert.equal(await page.evaluate(() => window.SudaRoster.snapshot.state),'ready');
            assert.deepEqual(await page.evaluate(() => {
                const s=window.SudaRoster.snapshot;return {generation:s.generation,membership:s.membership,mapping_generation:s.mapping_generation,availability_generation:s.availability_generation};
            }),scope);
            await expect(panel).toBeVisible(); await expect(trigger).toHaveAttribute('aria-expanded','true'); await expect(owner).toBeFocused();
            await focusedInside(page,panel);
            const menu=owner.locator('..');
            await expect(menu.locator('[role=menuitem]')).toHaveCount(7);
            await expect(menu.locator('[role=menuitem]:enabled')).toHaveCount(0);
            assert.equal(await actionCount(page),count,'Provisional roster sent an action');
            if(mobile) assert.equal(await page.evaluate(() => document.body.dataset.historyCovered),'true');
            await owner.press('Enter'); await expect(menu).toHaveAttribute('open','');
            if(process.env.SUDA_TEST_ARTIFACTS){
                fs.mkdirSync(process.env.SUDA_TEST_ARTIFACTS,{recursive:true});
                await page.screenshot({path:path.join(process.env.SUDA_TEST_ARTIFACTS,'retained-roster-'+width+'.png')});
            }
            await owner.press('Escape'); await expect(menu).not.toHaveAttribute('open',''); await expect(owner).toBeFocused();
            if(mobile) await expect(panel).toHaveAttribute('aria-modal','true');
        } finally {await held.release();}
        await current(page); await expect(owner).toBeFocused(); await focusedInside(page,panel);
        await expect(page.getByText('Joined'+width,{exact:true}).and(page.locator('.member-nickname'))).toHaveCount(1);
        await expect(owner.locator('..').locator('.member-whois')).toBeEnabled();
        if(mobile) {await page.keyboard.press('Escape');await expect(trigger).toBeFocused();}
    }
}

async function lossCases(page, fixture) {
    await page.setViewportSize({width:390,height:320}); await current(page);
    const trigger=page.locator('#workspace-members-toggle'),nav=page.locator('#workspace-nav-toggle'),panel=page.locator('#workspace-roster');
    await trigger.click();
    await fixture('lose');
    await expect(trigger).toBeHidden(); await expect(panel).toBeHidden(); await expect(nav).toBeFocused();
    assert.equal(await page.evaluate(() => document.body.dataset.historyCovered),undefined);
    await fixture('rejoin'); await current(page); await expect(trigger).toBeVisible();
    await trigger.click();
    const held=await holdSocketFrame(page,'members.open');
    try {
        await fixture('capability'); await held.ready();
        await expect(trigger).toBeHidden(); await expect(panel).toBeHidden(); await expect(nav).toBeFocused();
    } finally {await held.release();}
    await current(page); await expect(trigger).toBeVisible();
    await trigger.click();
    await page.evaluate(() => {window.socketProbe.outage=true;window.socketProbe.connections.at(-1).close();});
    await expect(trigger).toBeHidden(); await expect(panel).toBeHidden(); await expect(nav).toBeFocused();
    await page.evaluate(() => {window.socketProbe.outage=false;window.dispatchEvent(new Event('online'));});
    await current(page); await expect(trigger).toBeVisible();
}

async function whoisCases(page, fixture) {
    await page.setViewportSize({width:390,height:320}); await current(page);
    const panel=page.locator('#workspace-roster');
    await page.locator('#workspace-members-toggle').click(); await alpha(page).click();
    await alpha(page).locator('..').getByRole('menuitem',{name:'Look up Alpha',exact:true}).click();
    await fixture('long-whois');
    await expect(page.locator('#whois-status')).toContainText('IRC details for Alpha');
    await expect(alpha(page)).toBeFocused(); await focusedInside(page,panel);
    const geometry=await page.locator('#member-whois').evaluate(node => ({height:node.getBoundingClientRect().height,view:innerHeight,scroll:node.scrollHeight,client:node.clientHeight}));
    assert.ok(geometry.height<=geometry.view*.35+1,JSON.stringify(geometry));
    assert.ok(geometry.scroll>geometry.client,'WHOIS fixture must exercise internal scrolling');
    const close=page.locator('#workspace-roster-close');
    await close.focus(); await page.keyboard.press('Shift+Tab'); await focusedInside(page,panel);
    await page.keyboard.press('Tab'); await expect(close).toBeFocused(); await focusedInside(page,panel);
    await page.keyboard.press('Escape');
}
const readRequests = page => page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'conversation.read'));

async function readCoverageCases(page, fixture) {
    await page.setViewportSize({width:390,height:500}); await current(page);
    const log = page.locator('#history-log'), arrivals = page.locator('#new-messages');
    const last = page.locator('#history-messages tbody tr[data-archive-id]').last();
    const scrollEnd = () => log.evaluate(node => { node.scrollTop = node.scrollHeight; });
    const lastRead = async () => (await readRequests(page)).at(-1)?.params.displayed;
    const frames = () => page.evaluate(() => new Promise(resolve =>
        requestAnimationFrame(() => requestAnimationFrame(() => requestAnimationFrame(resolve)))));
    await scrollEnd();
    await expect.poll(lastRead).toBe(await last.getAttribute('data-archive-id'));
    await log.evaluate(node => { node.scrollTop = 125; });
    await submitNames(page, 'Enter');
    await expect(page.locator('#workspace-roster-close')).toBeFocused();

    const before = await readRequests(page);
    const incoming = 'Unread while the Members drawer covers history';
    await fixture('message', incoming);
    await expect(last.locator('pre')).toHaveText(incoming);
    await scrollEnd(); await frames();
    assert.deepEqual(await readRequests(page), before, 'The covered live end sent a read acknowledgement');
    await expect(arrivals).toBeVisible();

    // Closing restores the older passage captured on opening. Catch up explicitly.
    await page.keyboard.press('Escape');
    await expect(page.locator('#draft')).toBeFocused();
    assert.equal(await log.evaluate(node => node.scrollTop), 125);
    await frames();
    assert.deepEqual(await readRequests(page), before, 'Dismissal marked an unseen message read');
    await arrivals.click();
    await expect.poll(lastRead).toBe(await last.getAttribute('data-archive-id'));
    await expect(arrivals).toBeHidden();
}

async function namesCases(page, fixture) {
    await page.setViewportSize({width:1100,height:600}); await current(page);
    const draft = page.locator('#draft'), panel = page.locator('#workspace-roster');
    const trigger = page.locator('#workspace-members-toggle'), close = page.locator('#workspace-roster-close');
    const log = page.locator('#history-log');
    await log.evaluate(node => { node.scrollTop = 125; });
    const passage = await log.evaluate(node => node.scrollTop);
    const requests = () => page.evaluate(() => window.socketProbe.requests.map(r => r.op));
    const openingRequests = await requests(), wire = await fixture('wire-counts');
    const members = await page.locator('.member-row').evaluateAll(rows => rows.map(row => row.dataset.member));
    await trigger.click(); await expect(panel).toBeHidden();
    await submitNames(page, 'Enter', '/names Alpha');
    await expect(page.locator('#send-status')).toHaveText('Use /names without arguments.');
    await expect(draft).toHaveValue('/names Alpha'); await expect(panel).toBeHidden();
    await submitNames(page, 'Enter', '/NaMeS');
    await expect(draft).toHaveValue(''); await expect(page.locator('#members-heading')).toBeFocused();
    await expect(panel).toBeVisible();
    await submitNames(page, 'Space');
    await expect(draft).toHaveValue(''); await expect(panel).toBeVisible();
    await expect(trigger).toHaveAttribute('aria-expanded','true');
    assert.deepEqual(await page.locator('.member-row').evaluateAll(rows => rows.map(row => row.dataset.member)), members);
    assert.equal(await log.evaluate(node => node.scrollTop), passage);
    assert.deepEqual(await requests(), openingRequests, 'Desktop /names emitted a WSS request');
    assert.deepEqual(await fixture('wire-counts'), wire);

    await page.setViewportSize({width:390,height:500});
    await trigger.click(); await expect(close).toBeFocused();
    await expect(panel).toHaveAttribute('aria-modal','true');
    assert.deepEqual(await page.locator('.member-row').evaluateAll(rows => rows.map(row => row.dataset.member)), members);
    await page.keyboard.press('Escape'); await expect(trigger).toBeFocused();

    const held = await holdSocketRequest(page, 'submission.send');
    const recoveryText = 'Unresolved chat before opening Members';
    await draft.fill(recoveryText); await draft.press('Enter');
    const request = await held.ready();
    const saved = () => page.locator('#composer').evaluate(form => {
        const {account, server, kind} = form.dataset;
        return JSON.parse(sessionStorage.getItem('SudaGureumDraft:0.9:' +
            JSON.stringify([account, server, kind, form.elements.conversation.value])));
    });
    const {pending} = await saved();
    assert.equal(pending.id, request.params.id);
    assert.equal(pending.text, recoveryText);

    const pendingRequests = await requests();
    await submitNames(page, 'Space');
    await expect(close).toBeFocused();
    assert.equal(await page.evaluate(() => document.body.dataset.historyCovered), 'true');
    assert.deepEqual((await saved()).pending, pending);
    assert.deepEqual(await requests(), pendingRequests, 'Mobile /names emitted a WSS request');

    // An open modal prevents a second physical submit. Exercise the dispatcher while it is open.
    await page.evaluate(() => {
        const draft = document.getElementById('draft');
        draft.value = '/names';
        draft.dispatchEvent(new Event('input', {bubbles:true}));
        draft.form.requestSubmit();
    });
    await expect(panel).toHaveAttribute('aria-modal','true'); await expect(close).toBeFocused();
    assert.deepEqual((await saved()).pending, pending);
    assert.deepEqual(await requests(), pendingRequests);
    await page.keyboard.press('Escape'); await expect(draft).toBeFocused();

    // Lose the response before the service receives the held chat, keeping its real attempt binding.
    await page.evaluate(() => { window.socketProbe.outage = true; window.socketProbe.connections.at(-1).close(); });
    await expect(page.locator('#send-availability')).toContainText('Live updates are unavailable.');
    const offlineRequests = await requests();
    await submitNames(page, 'Enter');
    await expect(close).toBeFocused();
    await expect(page.locator('#members-status')).toHaveText('Live members unavailable.');
    await expect(page.locator('.member-row')).toHaveCount(0);
    assert.deepEqual((await saved()).pending, pending);
    assert.deepEqual(await requests(), offlineRequests, 'Offline /names emitted a WSS request');
    await expect(page.locator('[data-recover-id="' + pending.id + '"]')).toBeAttached();
    await close.click(); await expect(draft).toBeFocused();
    await submitNames(page, 'Space');
    await expect(close).toBeFocused();
    await expect(page.locator('#members-status')).toBeVisible();

    const recovery = await holdSocketFrame(page, 'submission.get');
    await page.evaluate(() => { window.socketProbe.outage = false; window.dispatchEvent(new Event('online')); });
    await recovery.ready(); await current(page);
    await expect(panel).toHaveAttribute('aria-modal','true'); await expect(close).toBeFocused();
    await page.keyboard.press('Escape'); await expect(draft).toBeFocused();
    await draft.fill('Newer edit during chat recovery');
    await recovery.release();
    const failed = page.locator('tr[data-submission-id="' + pending.id + '"][data-send-state="failed"]');
    await expect(failed).toHaveCount(1);
    await expect(draft).toHaveValue('Newer edit during chat recovery');
    assert.equal((await saved()).lastAttempt.id, pending.id);
    assert.equal((await requests()).filter(op => op === 'submission.send').length, 0, 'Pending chat was replayed');
    await failed.locator('[data-recover-id]').click();
    await expect(draft).toHaveValue(recoveryText);
    assert.deepEqual(await fixture('wire-counts'), wire, '/names or recovery wrote NAMES or PRIVMSG');
}
async function expiryCases(page) {
    await page.setViewportSize({width:1100,height:600}); await current(page);
    const panel = page.locator('#workspace-roster'), status = page.locator('#live-status');
    const close = page.locator('#workspace-roster-close'), log = page.locator('#history-log');
    const covered = () => page.evaluate(() => document.body.dataset.historyCovered);
    const logIsolated = () => log.evaluate(node => !!node.closest('[inert]'));

    // Set the explicit desktop reveal before opening on mobile. Revocation retires both.
    await submitNames(page, 'Enter'); await expect(panel).toBeVisible();
    await page.setViewportSize({width:390,height:500});
    await submitNames(page, 'Space'); await expect(close).toBeFocused();
    const probe = page.waitForResponse(response => new URL(response.url()).pathname === '/session' && response.status() === 204);
    await page.evaluate(() => { window.socketProbe.outage = true; window.socketProbe.connections.at(-1).close(); });
    await probe;
    await expect(page.locator('#members-status')).toHaveText('Live members unavailable.');
    await expect(panel).toHaveAttribute('aria-modal','true'); await expect(close).toBeFocused();
    assert.equal(await covered(), 'true'); assert.equal(await logIsolated(), true);
    await page.evaluate(() => { window.socketProbe.outage = false; window.dispatchEvent(new Event('online')); });
    await current(page);
    await expect(panel).toHaveAttribute('aria-modal','true'); await expect(close).toBeFocused();

    const before = await readRequests(page);
    const expiry = page.waitForResponse(response => new URL(response.url()).pathname === '/session' && response.status() === 401);
    const logout = await page.request.post(new URL('/logout', page.url()).href, {maxRedirects:0});
    assert.equal(logout.status(), 303);
    await page.evaluate(() => window.socketProbe.connections.at(-1).close());
    await expiry;
    await expect(status).toHaveText('Session expired. Sign in again to continue.');
    await expect(status).toBeFocused();
    await expect(panel).toBeHidden(); await expect(panel).not.toHaveAttribute('aria-modal','true');
    await expect(page.locator('#workspace-backdrop')).toBeHidden();
    assert.equal(await covered(), undefined); assert.equal(await logIsolated(), false);
    await page.locator('#draft').fill('/names'); await expect(page.locator('#send')).toBeDisabled();
    await page.setViewportSize({width:1100,height:600});
    await expect(panel).toBeHidden();
    await expect(page.locator('#workspace-members-toggle')).toBeHidden();
    assert.deepEqual(await readRequests(page), before, 'Expiry dismissal sent a read acknowledgement');
}
module.exports={focusCases,refreshCases,lossCases,whoisCases,submitNames};

if(require.main===module) {
    const readline=require('node:readline'),lines=readline.createInterface({input:process.stdin}),input=lines[Symbol.asyncIterator]();
    const fixture=async(...args)=>{process.stdout.write(JSON.stringify(args)+'\n');const next=await input.next();assert.ok(!next.done);return JSON.parse(next.value);};
    (async()=>{const browser=await chromium.launch({channel:process.argv[2]||'chrome'});try{
        const page=await browser.newPage({ignoreHTTPSErrors:true,viewport:{width:1100,height:800}}),errors=[];
        page.on('pageerror',e=>errors.push(e.message));await watchSocket(page);
        await page.goto('https://localhost:44444/history');await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);await page.getByRole('button',{name:'Sign in',exact:true}).click();
        await readySocket(page);await current(page);
        await expect.poll(()=>page.locator('.member-row').count()).toBeGreaterThan(150);
        await focusCases(page);await refreshCases(page,fixture);await lossCases(page,fixture);await whoisCases(page,fixture);
        await readCoverageCases(page,fixture);await namesCases(page,fixture);
        const artifacts=process.env.SUDA_TEST_ARTIFACTS;if(artifacts){fs.mkdirSync(artifacts,{recursive:true});await page.locator('#workspace-members-toggle').click();await page.screenshot({path:path.join(artifacts,'drawer-whois-focus.png')});}
        assert.equal(await page.evaluate(()=>window.socketProbe.connections.filter(s=>s.readyState===WebSocket.OPEN).length),1);
        await expiryCases(page);
        assert.deepEqual(errors,[]);
        process.stderr.write('PASS: real Chrome retained roster JOIN refresh, stale action gates, visible Tab wrap, nested Escape, WHOIS, capability loss, /names recovery, covered reads and session revocation\n');
    }finally{lines.close();await browser.close();}})().catch(e=>{console.error(e);lines.close();process.exitCode=1;});
}
