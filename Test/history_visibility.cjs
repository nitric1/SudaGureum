const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout:15000});
const reads = page => page.evaluate(() => window.socketProbe.requests.filter(r => r.op === 'conversation.read'));
const settle = page => page.waitForTimeout(200);
const lastID = page => page.locator('#history-messages tbody tr').last().getAttribute('data-archive-id');
async function visibilityCases(page, fixture) {
    const log = page.locator('#history-log'), content = page.locator('.workspace-content');
    const end = () => log.evaluate(node => { node.scrollTop=node.scrollHeight; });
    const arrived = text => expect(page.getByText(text, {exact:true}).and(page.locator('tbody pre'))).toHaveCount(1);
    await page.setViewportSize({width:760,height:650});
    await end(); await settle(page);
    await content.evaluate(node => { node.dataset.readTestClipped='true'; });
    await end(); await settle(page);
    const geometry = await page.evaluate(() => {
        const row=document.querySelector('#history-messages tbody').lastElementChild.getBoundingClientRect();
        const clip=document.querySelector('.workspace-content'); const bounds=clip.getBoundingClientRect();
        return {rowBottom:row.bottom,clipBottom:bounds.top+clip.clientTop+clip.clientHeight,screenBottom:innerHeight};
    });
    assert.ok(geometry.rowBottom > geometry.clipBottom+10 && geometry.rowBottom < geometry.screenBottom, JSON.stringify(geometry));
    let count=(await reads(page)).length;
    const clippedPosition = await log.evaluate(node => node.scrollTop);
    await fixture('messages','ancestor-clipped incoming'); await arrived('ancestor-clipped incoming');
    await settle(page); assert.equal((await reads(page)).length,count,'Ancestor-clipped last row was acknowledged');
    assert.equal(await log.evaluate(node => node.scrollTop),clippedPosition,'Clipped history auto-followed hidden arrivals');
    await expect(page.locator('#new-messages')).toHaveText('New messages (1)');
    // Explicitly catch up inside the still-clipped log; the indicator must remain until actual visibility.
    await end(); await settle(page);
    assert.equal((await reads(page)).length,count);
    await expect(page.locator('#new-messages')).toHaveText('New messages (1)');
    // Move only the ancestor to expose the final row; no application event may be needed.
    await content.evaluate(node => { const row=document.querySelector('#history-messages tbody').lastElementChild.getBoundingClientRect(); const bounds=node.getBoundingClientRect(); node.scrollTop+=row.bottom-bounds.top-node.clientTop-node.clientHeight+1; });
    await expect.poll(async () => (await reads(page)).length).toBeGreaterThan(count);
    assert.equal((await reads(page)).at(-1).params.displayed,await lastID(page));
    await expect(page.locator('#new-messages')).toBeHidden();
    await content.evaluate(node => { delete node.dataset.readTestClipped; node.scrollTop=0; });
    await page.setViewportSize({width:1100,height:800}); await end(); await settle(page);
    const draft=page.locator('#draft'), chooser=page.locator('#nickname-completion');
    const open = async () => { await draft.fill('Al'); await draft.press('Tab'); await expect(chooser).toBeVisible(); };
    const overlaps = async selector => page.evaluate(selector => {
        const a=document.querySelector(selector).getBoundingClientRect(),b=document.getElementById('history-log').getBoundingClientRect();
        return a.top<b.bottom && a.bottom>b.top && a.left<b.right && a.right>b.left;
    },selector);
    await open(); assert.equal(await overlaps('#nickname-completion'),true,'Completion must actually overlap the log');
    count=(await reads(page)).length;
    await fixture('messages','completion-covered incoming'); await arrived('completion-covered incoming');
    await page.evaluate(() => document.dispatchEvent(new CustomEvent('sudagureum:visibility')));
    await settle(page); assert.equal((await reads(page)).length,count,'Completion-covered incoming was acknowledged');
    await expect(page.locator('#new-messages')).toContainText('1');
    await draft.press('Escape'); await settle(page);
    assert.equal((await reads(page)).length,count,'Dismissal marked the unseen incoming row');
    await expect(page.locator('#new-messages')).toBeVisible();
    await page.locator('#new-messages').click();
    await expect.poll(async () => (await reads(page)).length).toBeGreaterThan(count);
    assert.equal((await reads(page)).at(-1).params.displayed,await lastID(page));
    // A last row scrolled into view while covered stays unread until dismissal itself wakes reading.
    await end(); await settle(page); await open(); count=(await reads(page)).length;
    await fixture('messages','completion-dismiss incoming'); await arrived('completion-dismiss incoming');
    await end(); await settle(page);
    assert.equal((await reads(page)).length,count); await expect(page.locator('#new-messages')).toBeVisible();
    await draft.press('Escape');
    await expect.poll(async () => (await reads(page)).length).toBeGreaterThan(count);
    await expect(page.locator('#new-messages')).toBeHidden();
    assert.equal((await reads(page)).at(-1).params.displayed,await lastID(page));
    await draft.fill(''); await end(); await settle(page);
    const menu=page.locator('#members-list .member-menu').first();
    await menu.evaluate(node => { node.dataset.readTestMenu='true'; });
    await menu.locator('summary').click();
    assert.equal(await overlaps('.member-menu[open] [role=menu]'),true,'Actions must actually overlap the log');
    count=(await reads(page)).length;
    await fixture('messages','actions-covered incoming'); await arrived('actions-covered incoming');
    await end(); await settle(page);
    assert.equal((await reads(page)).length,count,'Open Actions menu advanced read');
    await expect(page.locator('#new-messages')).toHaveText('New messages (1)');
    await menu.locator('summary').click();
    await expect.poll(async () => (await reads(page)).length).toBeGreaterThan(count);
    assert.equal((await reads(page)).at(-1).params.displayed,await lastID(page));
    await expect(page.locator('#new-messages')).toBeHidden();
    await log.evaluate(node => { node.scrollTop -= 80; });
    await settle(page);
    const olderId = await log.evaluate(node => {
        const top = node.getBoundingClientRect().top;
        return Array.from(node.querySelectorAll('tr[data-archive-id]')).find(row => row.getBoundingClientRect().top > top + 10).id;
    });
    const olderNick = log.locator('#' + olderId + ' summary.history-nickname');
    const olderPosition = await log.evaluate(node => node.scrollTop);
    await olderNick.click();
    await page.keyboard.press('Escape');
    await expect(olderNick).toBeFocused();
    assert.equal(await log.evaluate(node => node.scrollTop),olderPosition,'Opening and closing actions shifted older history');
    await end(); await settle(page);
    const historyNickname = log.locator('tr[data-archive-id]').last().locator('summary.history-nickname');
    await historyNickname.click();
    const historyMenu = '#history-log .member-menu[open] [role=menu]';
    assert.equal(await overlaps(historyMenu),true,'History nickname actions must actually overlap the log');
    count=(await reads(page)).length;
    await fixture('messages','history nickname covered incoming'); await arrived('history nickname covered incoming');
    await end(); await settle(page);
    await expect(page.locator(historyMenu)).toBeVisible();
    assert.equal((await reads(page)).length,count,'Open history nickname menu advanced read');
    await page.keyboard.press('Escape');
    await expect.poll(async () => (await reads(page)).length).toBeGreaterThan(count);
    assert.equal((await reads(page)).at(-1).params.displayed,await lastID(page));
    await expect(page.locator('#new-messages')).toBeHidden();
    assert.ok(await log.evaluate(node => node.scrollHeight - node.clientHeight - node.scrollTop <= 1), 'Dismissal lost the live end');
    // The actual incoming rows remain present exactly once throughout every covering/dismissal cycle.
    for (const text of ['ancestor-clipped incoming','completion-covered incoming','completion-dismiss incoming','actions-covered incoming']) await arrived(text);
}
module.exports={visibilityCases};
if (require.main===module) {
    const readline=require('node:readline');
    const lines=readline.createInterface({input:process.stdin}), input=lines[Symbol.asyncIterator]();
    const fixture=async (...args)=>{process.stdout.write(JSON.stringify(args)+'\n');const line=await input.next();assert.ok(!line.done);return JSON.parse(line.value);};
    (async()=>{
        const browser=await chromium.launch({channel:process.argv[2]||'chrome'});
        try {
            const page=await browser.newPage({ignoreHTTPSErrors:true,viewport:{width:1100,height:800}}), errors=[];
            page.on('pageerror',e=>errors.push(e.message)); await watchSocket(page);
            await page.goto('https://localhost:44444/history');
            await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
            await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
            await page.getByRole('button',{name:'Sign in',exact:true}).click(); await readySocket(page);
            await expect.poll(()=>page.evaluate(()=>window.SudaRoster?.current)).toBe(true);
            await visibilityCases(page,fixture);
            if(process.env.SUDA_TEST_ARTIFACTS){fs.mkdirSync(process.env.SUDA_TEST_ARTIFACTS,{recursive:true});await page.screenshot({path:path.join(process.env.SUDA_TEST_ARTIFACTS,'read-visibility.png')});}
            assert.deepEqual(errors,[]);process.stderr.write('PASS: actual Chrome ancestor clipping, completion and Actions covered reads, dismissal and retained incoming messages\n');
        } finally {lines.close();await browser.close();}
    })().catch(e=>{console.error(e);lines.close();process.exitCode=1;});
}
