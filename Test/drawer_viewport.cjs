const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout:15000});

async function geometry(page) {
    return page.evaluate(() => {
        const node = document.activeElement, panel = node.closest('.workspace-drawer-open');
        const rect = n => {const r=n.getBoundingClientRect();return {top:r.top,bottom:r.bottom,left:r.left,right:r.right};};
        const view = visualViewport;
        const area = {top:view.offsetTop,left:view.offsetLeft,bottom:view.offsetTop+view.height,right:view.offsetLeft+view.width};
        for(let parent=node.parentElement;parent&&panel?.contains(parent);parent=parent.parentElement) {
            const r=parent.getBoundingClientRect(),css=getComputedStyle(parent);
            if(parent===panel||/(auto|scroll|hidden|clip|overlay)/.test(css.overflowY)) {
                area.top=Math.max(area.top,r.top+parent.clientTop);area.bottom=Math.min(area.bottom,r.top+parent.clientTop+parent.clientHeight);
            }
            if(parent===panel||/(auto|scroll|hidden|clip|overlay)/.test(css.overflowX)) {
                area.left=Math.max(area.left,r.left+parent.clientLeft);area.right=Math.min(area.right,r.left+parent.clientLeft+parent.clientWidth);
            }
        }
        const output=document.getElementById('member-whois');
        if(output&&!output.hidden&&document.getElementById('members-list')?.contains(node)) area.top=Math.max(area.top,output.getBoundingClientRect().bottom);
        return {name:node.getAttribute('aria-label')||node.textContent.trim(),target:rect(node),area,panel:panel&&rect(panel),
            view:{top:view.offsetTop,left:view.offsetLeft,height:view.height,width:view.width,scale:view.scale},
            layout:{height:innerHeight,width:innerWidth},log:document.getElementById('history-log').scrollTop};
    });
}
async function visibleFocus(page, records, label) {
    await expect.poll(async()=>{
        const g=await geometry(page),r=g.target,a=g.area;
        return Boolean(g.panel&&r.top>=a.top-1&&r.bottom<=a.bottom+1&&r.left>=a.left-1&&r.right<=a.right+1);
    },{message:label+' must be inside the actual clipped visual viewport'}).toBe(true);
    const g=await geometry(page);records.push({label,...g});return g;
}
async function viewportCases(page) {
    const cdp=await page.context().newCDPSession(page),records=[];
    await page.setViewportSize({width:390,height:844});
    const log=page.locator('#history-log');await log.evaluate(node=>{node.scrollTop=125;});
    await page.waitForTimeout(100);const before=await log.evaluate(node=>node.scrollTop);
    for(const kind of ['navigation','roster']) {
        const trigger=page.locator(kind==='navigation'?'#workspace-nav-toggle':'#workspace-members-toggle');
        const panel=page.locator('#workspace-'+kind),close=page.locator('#workspace-'+kind+'-close');
        await trigger.press('Enter');await expect(close).toBeFocused();
        await cdp.send('Emulation.setPageScaleFactor',{pageScaleFactor:2});
        await expect.poll(()=>page.evaluate(()=>visualViewport.height)).toBe(422);
        assert.equal(await page.evaluate(()=>innerHeight),844);
        await visibleFocus(page,records,kind+' initial zoom');
        assert.ok(await panel.evaluate(node=>node.scrollHeight>node.clientHeight),'Real fixture must have a long '+kind+' drawer');
        for(let i=0;i<40;i++) {await page.keyboard.press('Tab');await visibleFocus(page,records,kind+' next '+i);}
        for(let i=0;i<5;i++) {await page.keyboard.press('Shift+Tab');await visibleFocus(page,records,kind+' previous '+i);}
        await close.focus();await page.keyboard.press('Shift+Tab');await visibleFocus(page,records,kind+' reverse wrap');
        await page.keyboard.press('Tab');await expect(close).toBeFocused();await visibleFocus(page,records,kind+' forward wrap');
        await page.keyboard.press('Shift+Tab');
        const focused=await page.locator(':focus').elementHandle(),name=await focused.getAttribute('aria-label');
        await page.setViewportSize({width:390,height:600});await visibleFocus(page,records,kind+' layout resize');
        assert.equal(await focused.evaluate(node=>node===document.activeElement),true,'Resize changed the focused control');
        await cdp.send('Emulation.setPageScaleFactor',{pageScaleFactor:1.5});await visibleFocus(page,records,kind+' zoom resize');
        assert.equal(await focused.evaluate(node=>node===document.activeElement),true,'Resize changed the focused control');
        if(kind==='roster') {
            assert.match(name,/Actions for/);await page.keyboard.press('Enter');await page.keyboard.press('Tab');
            await visibleFocus(page,records,'nested Actions next');await page.keyboard.press('Escape');
            await expect(page.getByRole('button',{name,exact:true})).toBeFocused();
            await visibleFocus(page,records,'nested Actions Escape');await expect(panel).toHaveAttribute('aria-modal','true');
        }
        assert.equal(await log.evaluate(node=>node.scrollTop),before,'Zoom/drawer focus moved the main log');
        await cdp.send('Emulation.setPageScaleFactor',{pageScaleFactor:1});
        await page.setViewportSize({width:390,height:844});await page.keyboard.press('Escape');await expect(trigger).toBeFocused();
    }
    // Preserve actual zoom while dismissing both opposing drawers after a genuine viewport pan.
    for(const kind of ['navigation','roster']) for(const dismissal of ['backdrop','Escape']) {
        const trigger=page.locator(kind==='navigation'?'#workspace-nav-toggle':'#workspace-members-toggle');
        await trigger.evaluate(node=>node.focus({preventScroll:true}));
        await cdp.send('Emulation.setPageScaleFactor',{pageScaleFactor:2});
        await cdp.send('Input.dispatchTouchEvent',{type:'touchStart',touchPoints:[{x:360,y:780,id:0}]});
        for(let i=1;i<=12;i++) {
            await cdp.send('Input.dispatchTouchEvent',{type:'touchMove',touchPoints:[{x:360-i*15,y:780-i*25,id:0}]});
            await page.waitForTimeout(20);
        }
        await cdp.send('Input.dispatchTouchEvent',{type:'touchEnd',touchPoints:[]});
        await expect.poll(()=>page.evaluate(()=>visualViewport.offsetTop)).toBeGreaterThan(0);
        await expect.poll(()=>page.evaluate(()=>visualViewport.offsetLeft)).toBeGreaterThan(0);
        const pannedLog=await log.evaluate(node=>node.scrollTop);
        await page.keyboard.press('Enter');
        for(let i=0;i<25;i++) {await visibleFocus(page,records,kind+' panned '+dismissal+' next '+i);await page.keyboard.press('Tab');}
        await page.keyboard.press('Shift+Tab');await visibleFocus(page,records,kind+' panned previous');
        if(process.env.SUDA_TEST_ARTIFACTS) {
            fs.mkdirSync(process.env.SUDA_TEST_ARTIFACTS,{recursive:true});
            await page.screenshot({path:path.join(process.env.SUDA_TEST_ARTIFACTS,kind+'-'+dismissal+'-zoomed-open.png')});
        }
        if(dismissal==='backdrop') {
            const point=await page.evaluate(kind=>{
                const r=document.querySelector('.workspace-drawer-open').getBoundingClientRect(),v=visualViewport;
                const left=kind==='navigation'?r.right:v.offsetLeft,right=kind==='navigation'?v.offsetLeft+v.width:r.left;
                return {gap:right-left,x:(left+right)/2-v.offsetLeft,y:v.height/2};
            },kind);
            assert.ok(point.gap>=31,'Zoom must retain a clickable backdrop strip: '+JSON.stringify(point));
            await page.mouse.click(point.x,point.y);
        } else await page.keyboard.press('Escape');
        await expect(page.locator('#workspace-'+kind)).toBeHidden();await expect(trigger).toBeFocused();
        await expect.poll(async()=>{const g=await geometry(page),r=g.target,a=g.area;
            return r.top>=a.top-1&&r.bottom<=a.bottom+1&&r.left>=a.left-1&&r.right<=a.right+1;
        },{message:kind+' opener must be visible without resetting zoom'}).toBe(true);
        const restored=await geometry(page);records.push({label:kind+' '+dismissal+' restored opener',...restored});
        assert.equal(restored.view.scale,2,'Dismissal changed user zoom');
        if(process.env.SUDA_TEST_ARTIFACTS)
            await page.screenshot({path:path.join(process.env.SUDA_TEST_ARTIFACTS,kind+'-'+dismissal+'-zoomed-opener.png')});
        assert.equal(await log.evaluate(node=>node.scrollTop),pannedLog,'Zoom dismissal moved main history');
        assert.equal(pannedLog,before,'Panning/drawer focus moved the saved log passage');
    }
    const artifacts=process.env.SUDA_TEST_ARTIFACTS;
    if(artifacts) {
        fs.mkdirSync(artifacts,{recursive:true});
        await page.screenshot({path:path.join(artifacts,'drawer-visual-viewport.png')});
        fs.writeFileSync(path.join(artifacts,'drawer-visual-viewport.json'),JSON.stringify(records,null,2));
    }
    await cdp.send('Emulation.setPageScaleFactor',{pageScaleFactor:1});
    await cdp.detach();
    return records;
}
module.exports={viewportCases};
if(require.main===module) {
    (async()=>{const browser=await chromium.launch({channel:process.argv[2]||'chrome'});try{
        const page=await browser.newPage({ignoreHTTPSErrors:true,viewport:{width:390,height:844},isMobile:true,hasTouch:true}),errors=[];
        page.on('pageerror',e=>errors.push(e.message));await watchSocket(page);
        await page.goto('https://localhost:44444/history');await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);await page.getByRole('button',{name:'Sign in',exact:true}).click();
        await readySocket(page);await expect.poll(()=>page.evaluate(()=>window.SudaRoster?.current)).toBe(true);
        await expect.poll(()=>page.locator('.member-row').count()).toBeGreaterThan(150);
        await expect.poll(()=>page.locator('#workspace-catalog a').count()).toBeGreaterThan(60);
        const records=await viewportCases(page);assert.deepEqual(errors,[]);
        assert.equal(await page.evaluate(()=>window.socketProbe.connections.filter(s=>s.readyState===WebSocket.OPEN).length),1);
        console.log('PASS: actual Chrome scale2, layout844/visual422, long nav/roster next/back/wrap, nested Escape, resize, nonzero offsets and zoom-preserving backdrop/Escape dismissal; '+records.length+' visible focus checks');
    }finally{await browser.close();}})().catch(e=>{console.error(e);process.exitCode=1;});
}
