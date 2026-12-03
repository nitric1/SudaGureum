const assert=require('node:assert/strict');
const fs=require('node:fs'),path=require('node:path'),readline=require('node:readline');
const {chromium}=require('playwright');
const {submitNames}=require('./drawer_lifecycle.cjs');
const {expect:baseExpect}=require('playwright/test');
const expect=baseExpect.configure({timeout:15000});

async function gateRoster(page, mode) {
    await page.addInitScript(mode=>{
        const NativeSocket=window.WebSocket;
        const probe=window.rosterProbe={attempts:0,pending:[],holding:true,errors:[],wire:[],connections:[]};
        window.WebSocket=class extends NativeSocket {
            constructor(...args) {
                super(...args);probe.connections.push(this);const send=this.send.bind(this),operations=new Map();
                this.send=data=>{
                    const request=JSON.parse(data);operations.set(request.id,request.op);
                    if(request.op==='members.open') {
                        const attempt=++probe.attempts;
                        if(attempt===1&&mode!=='delayed') {
                            // The unchanged real service produces the failure; no response is fabricated.
                            const failed=mode==='failed'?{...request,params:{...request.params,fixture_invalid_parameter:true}}:{...request,params:{...request.params,generation:'retired-fixture-generation'}};
                            probe.wire.push(failed);return send(JSON.stringify(failed));
                        }
                        if(probe.holding) {probe.pending.push(()=>{probe.wire.push(request);send(data);});return;}
                    }
                    probe.wire.push(request);send(data);
                };
                this.addEventListener('message',event=>{
                    if(!event.isTrusted)return;
                    const frame=JSON.parse(event.data);
                    if(operations.get(frame.id)==='members.open'&&frame.type==='error')probe.errors.push(frame.error.code);
                });
            }
        };
    },mode);
}
async function release(page) {
    await page.evaluate(()=>{const p=window.rosterProbe;p.holding=false;p.pending.splice(0).forEach(send=>send());});
}
async function bounds(page, label, records) {
    const result=await page.locator('#members-status').evaluate(node=>{
        const r=node.getBoundingClientRect(),v=visualViewport,h=document.querySelector('.workspace-header').getBoundingClientRect();
        return {text:node.textContent,top:r.top,bottom:r.bottom,left:r.left,right:r.right,height:r.height,width:r.width,
            view:{top:v.offsetTop,left:v.offsetLeft,bottom:v.offsetTop+v.height,right:v.offsetLeft+v.width},headerHeight:h.height,
            next:node.nextElementSibling?.id,composer:!!node.closest('.workspace-composer'),role:node.getAttribute('role'),count:document.querySelectorAll('#members-status').length,
            logHeight:document.getElementById('history-log').getBoundingClientRect().height};
    });
    assert.ok(result.width>0&&result.height>1&&result.top>=result.view.top-1&&result.bottom<=result.view.bottom+1&&
        result.left>=result.view.left-1&&result.right<=result.view.right+1,JSON.stringify(result));
    assert.equal(result.count,1);assert.equal(result.role,'status');assert.ok(result.logHeight>100);
    if(result.composer)assert.equal(result.next,'composer-notices');
    if(await page.evaluate(()=>innerWidth<=760))assert.equal(result.headerHeight,40);
    await expect(page.locator('#composer-notices')).not.toContainText('You left');
    records.push({label,...result});
}
async function initialCase(browser, width, mode, fixture, records) {
    const page=await browser.newPage({ignoreHTTPSErrors:true,viewport:{width,height:844}}),errors=[];
    page.on('pageerror',e=>errors.push(e.message));await gateRoster(page,mode);
    try {
        await page.goto('https://localhost:44444/history');await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);await page.getByRole('button',{name:'Sign in',exact:true}).click();
        await page.waitForFunction(()=>window.rosterProbe.pending.length>0);
        const status=page.locator('#members-status'),members=page.locator('#workspace-members-toggle'),panel=page.locator('#workspace-roster');
        const text={delayed:'Loading members.',failed:'Live members could not be refreshed.',unavailable:'Live members unavailable.'}[mode];
        await expect(status).toHaveText(text);await expect(status).toBeVisible();
        if(mode!=='delayed')assert.deepEqual(await page.evaluate(()=>window.rosterProbe.errors),[mode==='failed'?'invalid_request':'stale_scope']);
        assert.equal(await page.evaluate(()=>window.SudaRoster.current),false);await expect(members).toBeHidden();await expect(panel).toBeHidden();
        await expect(page.locator('.member-row')).toHaveCount(0);await expect(page.locator('#draft')).toBeEditable();
        await expect(page.locator('#history-messages tbody tr[data-archive-id]')).not.toHaveCount(0);
        await bounds(page,width+' '+mode+' initial',records);
        records.push({label:width+' '+mode+' native service errors',errors:await page.evaluate(()=>window.rosterProbe.errors)});
        assert.equal(await status.evaluate(n=>!!n.closest('.workspace-composer')),true);
        if(process.env.SUDA_TEST_ARTIFACTS)await page.screenshot({path:path.join(process.env.SUDA_TEST_ARTIFACTS,width+'-'+mode+'-initial.png')});
        const requestAttempts = () => page.evaluate(() => window.rosterProbe.attempts);
        const openAttempts = await requestAttempts(), wire = await fixture('wire-counts');
        await submitNames(page, mode === 'delayed' ? 'Enter' : 'Space');
        await expect(panel).toBeVisible(); await expect(status).toHaveText(text);
        assert.equal(await status.evaluate(node => !!node.closest('#workspace-roster')), true);
        await expect(page.locator('.member-row')).toHaveCount(0);
        await expect(page.locator(width <= 760 ? '#workspace-roster-close' : '#members-heading')).toBeFocused();
        assert.equal(await requestAttempts(), openAttempts, '/names requested an additional roster');
        assert.deepEqual(await fixture('wire-counts'), wire);
        if (width <= 760) {
            await page.keyboard.press('Escape'); await expect(page.locator('#draft')).toBeFocused();
        }
        await release(page);await expect.poll(()=>page.evaluate(()=>window.SudaRoster.current)).toBe(true);
        await expect(members).toBeVisible();await expect(page.locator('.member-row')).not.toHaveCount(0);
        await expect(page.locator('.workspace-composer #members-status')).toHaveCount(0);
        assert.equal(await status.evaluate(n=>n.classList.contains('visually-hidden')),true);
        const log=page.locator('#history-log');await log.evaluate(n=>{n.scrollTop=125;});const saved=await log.evaluate(n=>n.scrollTop);
        await page.evaluate(()=>{window.rosterProbe.holding=true;});
        await fixture('join','Status'+width+mode);
        await page.waitForFunction(()=>window.rosterProbe.pending.length>0);
        await expect(status).toHaveText('Updating channel members.');await expect(status).toBeVisible();
        await expect(members).toBeVisible();await expect(page.locator('.member-row button:enabled')).toHaveCount(0);
        await bounds(page,width+' '+mode+' retained stale',records);
        if(width<=760) {
            await members.click();await expect(status).toBeVisible();
            assert.equal(await status.evaluate(n=>!!n.closest('#workspace-roster')),true);
            await bounds(page,width+' '+mode+' stale drawer',records);
            await page.keyboard.press('Escape');await expect(status).toBeVisible();
        }
        const staleAttempts = await requestAttempts();
        await submitNames(page, 'Enter');
        await expect(panel).toBeVisible(); await expect(status).toHaveText('Updating channel members.');
        await expect(page.locator('.member-row button:enabled')).toHaveCount(0);
        assert.equal(await requestAttempts(), staleAttempts, '/names refreshed the stale roster');
        if (width <= 760) {
            await page.keyboard.press('Escape'); await expect(page.locator('#draft')).toBeFocused();
        }
        await release(page);await expect.poll(()=>page.evaluate(()=>window.SudaRoster.current)).toBe(true);
        await expect(page.locator('.workspace-composer #members-status')).toHaveCount(0);
        assert.equal(await log.evaluate(n=>n.scrollTop),saved,'Status changes moved history passage');
        assert.equal(await page.evaluate(()=>window.rosterProbe.connections.filter(s=>s.readyState===WebSocket.OPEN).length),1);
        if(width<=760) {
            await page.locator('#workspace-nav-toggle').click();
            await page.locator('#workspace-catalog a').filter({hasText:'SavedPeer'}).click();
        } else await page.locator('#workspace-catalog a').filter({hasText:'SavedPeer'}).click();
        await expect(page.locator('#composer')).toHaveAttribute('data-kind','peer');
        await expect(page.locator('#members-status')).toHaveCount(0);await expect(page.locator('#workspace-members-toggle')).toHaveCount(0);
        await expect(page.locator('#workspace-roster')).toHaveCount(0);
        const peerAttempts = await requestAttempts();
        for (const key of ['Enter', 'Space']) {
            await submitNames(page, key);
            await expect(page.locator('#send-status')).toHaveText('Members are available in channel conversations.');
            await expect(page.locator('#draft')).toHaveValue('/names');
        }
        assert.equal(await requestAttempts(), peerAttempts); assert.deepEqual(errors,[]);
    } finally {await page.close();}
}
const lines=readline.createInterface({input:process.stdin}),input=lines[Symbol.asyncIterator]();
const fixture=async(...args)=>{process.stdout.write(JSON.stringify(args)+'\n');const next=await input.next();assert.ok(!next.done);return JSON.parse(next.value);};
(async()=>{const browser=await chromium.launch({channel:process.argv[2]||'chrome'});try{
    const records=[],artifacts=process.env.SUDA_TEST_ARTIFACTS;if(artifacts)fs.mkdirSync(artifacts,{recursive:true});
    for(const width of [1100,390])for(const mode of ['delayed','failed','unavailable'])await initialCase(browser,width,mode,fixture,records);
    if(artifacts)fs.writeFileSync(path.join(artifacts,'member-status-geometry.json'),JSON.stringify(records,null,2));
    process.stderr.write('PASS: real first members.open delay/invalid_request/stale_scope, visible status, fresh and retained recovery, healthy zero row, 40px toolbar and no DM roster\n');
}finally{lines.close();await browser.close();}})().catch(e=>{console.error(e);lines.close();process.exitCode=1;});
