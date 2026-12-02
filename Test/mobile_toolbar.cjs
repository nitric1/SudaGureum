const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout:15000});
const lines = readline.createInterface({input:process.stdin});
const input = lines[Symbol.asyncIterator]();
const fixture = async (...args) => {
    process.stdout.write(JSON.stringify(args) + '\n');
    const next = await input.next(); assert.ok(!next.done); return JSON.parse(next.value);
};

(async () => {
    const browser = await chromium.launch({channel:process.argv[2] || 'chrome'});
    try {
        const page = await browser.newPage({ignoreHTTPSErrors:true}), errors = [];
        page.on('pageerror', error => errors.push(error.message));
        await watchSocket(page);
        await page.goto('https://localhost:44444/history');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button',{name:'Sign in',exact:true}).click();
        await readySocket(page);
        await expect.poll(() => page.evaluate(() => window.SudaRoster?.current)).toBe(true);
        const nav = page.locator('#workspace-nav-toggle'), members = page.locator('#workspace-members-toggle');
        const summary = page.locator('#workspace-details > summary'), log = page.locator('#history-log');
        const artifacts = process.env.SUDA_TEST_ARTIFACTS;
        fs.mkdirSync(artifacts,{recursive:true});
        const measurements = [];
        for (const width of [280,320,390,760,761]) {
            await page.setViewportSize({width,height:720});
            await expect(page.locator('.workspace-title')).toHaveText(process.env.SUDA_TEST_CHANNEL);
            await expect(page.locator('#workspace-topic')).toHaveText(process.env.SUDA_TEST_TOPIC);
            const mobile = width <= 760;
            if (mobile) await expect(nav).toBeVisible(); else await expect(nav).toBeHidden();
            await expect(members).toBeVisible();
            if (mobile) await expect(nav).toHaveAccessibleName('Conversations');
            else await expect(nav).toHaveAttribute('aria-label','Conversations');
            await expect(members).toHaveAccessibleName('Members');
            await expect(summary).toHaveAccessibleName('Details');
            const geometry = await page.evaluate(() => {
                const header = document.querySelector('.workspace-header');
                const rect = node => { const r=node.getBoundingClientRect(); return {left:r.left,right:r.right,top:r.top,bottom:r.bottom,width:r.width,height:r.height}; };
                const ids = ['#workspace-nav-toggle','.workspace-title','.workspace-context','#workspace-members-toggle','#workspace-details > summary'];
                const items = ids.map(selector => {const node=document.querySelector(selector);return {selector,...rect(node),visible:node.getClientRects().length>0};}).filter(node=>node.visible);
                return {width:innerWidth,header:rect(header),headerScroll:header.scrollWidth,headerClient:header.clientWidth,
                    documentWidth:document.documentElement.scrollWidth,items,
                    titleTruncated:document.querySelector('.workspace-title').scrollWidth>document.querySelector('.workspace-title').clientWidth,
                    topicTruncated:document.querySelector('.workspace-context').scrollWidth>document.querySelector('.workspace-context').clientWidth,
                    labels:[...header.querySelectorAll('.workspace-control-label')].map(node=>getComputedStyle(node).display)};
            });
            measurements.push(geometry);
            assert.ok(geometry.documentWidth <= width,JSON.stringify(geometry));
            assert.ok(geometry.headerScroll <= geometry.headerClient,JSON.stringify(geometry));
            assert.ok(geometry.header.height <= 40,JSON.stringify(geometry));
            if (mobile) {
                assert.equal(geometry.header.height,40);
                assert.ok(geometry.labels.every(display=>display==='none'));
                assert.ok(geometry.titleTruncated && geometry.topicTruncated);
            }
            for (const [index,item] of geometry.items.entries()) {
                assert.ok(item.width>0 && item.top>=geometry.header.top && item.bottom<=geometry.header.bottom,JSON.stringify(geometry));
                assert.ok(item.left>=geometry.header.left && item.right<=geometry.header.right,JSON.stringify(geometry));
                if (index) assert.ok(geometry.items[index-1].right<=item.left,JSON.stringify(geometry));
                if (mobile && item.selector.startsWith('#workspace-'))
                    assert.ok(item.width>=32 && item.height>=34,JSON.stringify(item));
            }
            await page.screenshot({path:path.join(artifacts,'toolbar-long-'+width+'.png')});
            await summary.click();
            await expect(page.locator('#topic-text')).toBeVisible();
            await expect(page.locator('#topic-text')).toHaveText(process.env.SUDA_TEST_TOPIC);
            await expect(page.locator('.details-content > h3')).toContainText(process.env.SUDA_TEST_CHANNEL);
            await page.keyboard.press('Escape'); await expect(summary).toBeFocused();
            if (mobile) {
                await nav.click(); await expect(page.locator('#workspace-navigation-close')).toBeFocused();
                await page.keyboard.press('Escape'); await expect(nav).toBeFocused();
                await log.evaluate(node => {node.scrollTop=node.scrollHeight;});
                await page.waitForTimeout(150);
                await members.click(); await expect(page.locator('#workspace-roster-close')).toBeFocused();
                const count = await page.evaluate(() => window.socketProbe.requests.filter(request=>request.op==='conversation.read').length);
                const text = 'Toolbar covered incoming at '+width;
                await fixture('messages',text);
                await expect(page.getByText(text,{exact:true}).and(page.locator('tbody pre'))).toHaveCount(1);
                await page.waitForTimeout(150);
                assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request=>request.op==='conversation.read').length),count);
                await page.keyboard.press('Escape'); await expect(members).toBeFocused();
                await expect(page.locator('#new-messages')).toBeVisible();
                await page.locator('#new-messages').click();
            }
        }
        fs.writeFileSync(path.join(artifacts,'toolbar-bounds.json'),JSON.stringify(measurements,null,2));
        assert.deepEqual(errors,[]);
        process.stderr.write('PASS: actual long IRC names/topics at 280/320/390/760/761, single 40px mobile toolbar, icons, accessible names, touch bounds, Details, focus and covered reads\n');
    } finally {lines.close();await browser.close();}
})().catch(error=>{console.error(error);lines.close();process.exitCode=1;});
