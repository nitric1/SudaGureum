'use strict';
const assert=require('node:assert/strict');
const {expect:baseExpect}=require('playwright/test');
const expect=baseExpect.configure({timeout:15000});
async function assertVisibleOutput(page,nickname){
 const trigger=page.getByRole('button',{name:'Actions for '+nickname,exact:true}),panel=page.locator('#member-whois');
 await expect(panel).toBeVisible();await expect(trigger).toBeFocused();
 if(await page.locator('#workspace-roster').getAttribute('aria-modal')==='true'){
  const close=page.getByRole('button',{name:'Close members',exact:true});await expect(close).toBeInViewport();
  assert.ok(await close.evaluate(node=>node.getBoundingClientRect().bottom)<=await panel.evaluate(node=>node.getBoundingClientRect().top)+1,'WHOIS covers the drawer close control');
 }
 const result=await page.evaluate(nickname=>{
  const scroller=document.getElementById('workspace-roster'),panel=document.getElementById('member-whois');
  const row=[...document.querySelectorAll('.member-row')].find(row=>row.dataset.nickname===nickname);
  const viewport=scroller.getBoundingClientRect(),output=panel.getBoundingClientRect(),owner=row.querySelector('summary').getBoundingClientRect();
  return {viewport:{top:Math.max(0,viewport.top),bottom:Math.min(innerHeight,viewport.bottom)},output:{top:output.top,bottom:output.bottom,left:output.left,right:output.right},owner:{top:owner.top,bottom:owner.bottom},width:innerWidth,windowY:scrollY};
 },nickname);
 assert.ok(result.output.top>=result.viewport.top-1&&result.output.bottom<=result.viewport.bottom+1,JSON.stringify(result));
 assert.ok(result.output.left>=-1&&result.output.right<=result.width+1,JSON.stringify(result));
 assert.ok(result.owner.top>=result.output.bottom-1&&result.owner.bottom<=result.viewport.bottom+1,'Selected Actions trigger is obscured: '+JSON.stringify(result));
 assert.equal(result.windowY,0,'WHOIS moved the document instead of the roster');
}
async function whoisVisibilityCases(page,reply,screenshot=async()=>{}){
 const nickname=index=>'Member'+String(index).padStart(3,'0');
 for(const [width,height,targets,label]of [[1280,800,[0,150],'desktop'],[390,844,[1,151],'mobile'],[280,482,[2,152],'mobile-narrow']]){
  await page.setViewportSize({width,height});
  if(width<=760){assert.ok(await page.locator('.workspace-header').evaluate(node=>node.getBoundingClientRect().height)<=40.1,'Mobile toolbar lost its compact row');await page.getByRole('button',{name:'Members',exact:true}).click();await expect(page.locator('#workspace-roster')).toHaveAttribute('aria-modal','true');}
  for(const index of targets){
   const name=nickname(index),trigger=page.getByRole('button',{name:'Actions for '+name,exact:true});
   await trigger.scrollIntoViewIfNeeded();
   const logTop=await page.locator('#history-log').evaluate(node=>node.scrollTop);
   await trigger.click();
   await page.getByRole('menuitem',{name:'Look up '+name,exact:true}).click();
   await expect(page.locator('#whois-status')).toHaveText('Looking up '+name+'…');
   await assertVisibleOutput(page,name);
   await reply(name);
   await expect(page.locator('#whois-status')).toHaveText('IRC details for '+name);
   await assertVisibleOutput(page,name);
   assert.equal(await page.locator('#history-log').evaluate(node=>node.scrollTop),logTop,'Growing WHOIS moved history outside the roster');
   assert.ok(await page.locator('#member-whois').evaluate(node=>node.scrollHeight>node.clientHeight),'Long WHOIS must use its bounded inner scroller');
   await screenshot(label+'-'+index);
   if(width<=760){
    await expect(page.locator('#workspace-roster')).toHaveAttribute('aria-modal','true');
    await page.setViewportSize({width,height:482});
    await expect.poll(()=>page.locator('#member-whois').evaluate(node=>node.getBoundingClientRect().height)).toBeLessThanOrEqual(170);
    await assertVisibleOutput(page,name);await screenshot('mobile-short-'+index);
    await page.setViewportSize({width,height});
   }
   await page.locator('#member-whois').focus();await page.locator('#member-whois').press('End');
   await expect.poll(()=>page.locator('#member-whois').evaluate(node=>node.scrollTop)).toBeGreaterThan(0);
   await trigger.focus();await assertVisibleOutput(page,name);
   await page.waitForTimeout(1100); // The native WHOIS path rate-limits explicit requests.
  }
  // Move keyboard intent to a distant member while the actual lookup remains pending.
  const pendingName=nickname(5),pendingTrigger=page.getByRole('button',{name:'Actions for '+pendingName,exact:true});
  await pendingTrigger.scrollIntoViewIfNeeded();await pendingTrigger.click();
  await page.getByRole('menuitem',{name:'Look up '+pendingName,exact:true}).click();
  await expect(page.locator('#whois-status')).toHaveText('Looking up '+pendingName+'…');
  for(let i=0;i<35;i++)await page.keyboard.press('Tab');
  const intended=page.getByRole('button',{name:'Actions for '+nickname(40),exact:true});
  await expect(intended).toBeFocused();await expect(intended).toBeInViewport();
  const scrollBefore=await page.locator('#workspace-roster').evaluate(node=>node.scrollTop);
  const logBefore=await page.locator('#history-log').evaluate(node=>node.scrollTop);
  assert.ok(scrollBefore>300,'Keyboard navigation did not leave the initiating member');
  await reply(pendingName);
  await expect(page.locator('#whois-status')).toHaveText('IRC details for '+pendingName);
  await page.waitForTimeout(100); // Include the panel ResizeObserver, not just synchronous result rendering.
  await expect(intended).toBeFocused();await expect(intended).toBeInViewport();
  const scrollAfter=await page.locator('#workspace-roster').evaluate(node=>node.scrollTop);
  assert.ok(scrollAfter>=scrollBefore-1,'Late WHOIS scrolled back to the initiating row: '+JSON.stringify({scrollBefore,scrollAfter}));
  assert.equal(await page.locator('#history-log').evaluate(node=>node.scrollTop),logBefore,'Late WHOIS moved inert history');
  await screenshot(label+'-late-response');
  await page.waitForTimeout(1100);
  if(width<=760){await page.getByRole('button',{name:'Close members',exact:true}).click();await expect(page.getByRole('button',{name:'Members',exact:true})).toBeFocused();}
 }
}
module.exports={whoisVisibilityCases};
if(require.main===module){
 const {chromium}=require('playwright'),readline=require('node:readline'),path=require('node:path');
 const input=readline.createInterface({input:process.stdin});const lines=input[Symbol.asyncIterator]();
 (async()=>{
  const browser=await chromium.launch({channel:process.argv[2]||'chrome'});
  try{
   const context=await browser.newContext({ignoreHTTPSErrors:true});
   const [name,...parts]=process.env.SUDA_TEST_COOKIE.split('=');await context.addCookies([{name,value:parts.join('='),domain:'localhost',path:'/',secure:true,httpOnly:true}]);
   const page=await context.newPage();const errors=[];page.on('pageerror',error=>errors.push(error.message));
   await page.goto('https://localhost:44444/history?conversation='+process.env.SUDA_TEST_CHANNEL);
   await expect(page.locator('.member-row')).toHaveCount(181);
   const reply=async nickname=>{process.stdout.write(JSON.stringify(['reply',nickname])+'\n');const next=await lines.next();assert.ok(!next.done);JSON.parse(next.value);};
   await whoisVisibilityCases(page,reply,async name=>{if(process.env.SUDA_TEST_ARTIFACTS)await page.screenshot({path:path.join(process.env.SUDA_TEST_ARTIFACTS,'whois-'+name+'.png')});});
   assert.deepEqual(errors,[]);console.error('PASS: WHOIS visible with 181 members at top/scrolled, bounded growing output, retained Actions focus and actual mobile drawer at 390/280px widths and 844/482px heights; pending keyboard intent survives late results');
  }finally{await browser.close();}
 })().catch(error=>{console.error(error);process.exitCode=1;}).finally(()=>input.close());
}
