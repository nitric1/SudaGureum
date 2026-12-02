const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');

(async () => {
    const browser = await chromium.launch({channel:process.argv[2] || 'chrome'});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors:true});
        const [name,...parts] = process.env.SUDA_TEST_COOKIE.split('=');
        await context.addCookies([{name,value:parts.join('='),domain:'localhost',path:'/',secure:true,httpOnly:true}]);
        const page = await context.newPage(), errors = [], cases = JSON.parse(process.env.SUDA_DM_CASES);
        page.on('pageerror', error => errors.push(error.message)); await watchSocket(page);
        const artifacts = process.env.SUDA_TEST_ARTIFACTS; fs.mkdirSync(artifacts,{recursive:true});
        const measurements = [];
        for (const width of [280,390]) {
            await page.setViewportSize({width,height:720});
            const displayed = [];
            for (const [index,item] of cases.entries()) {
                await page.goto('https://localhost:44444/history?conversation='+item.conversation);
                await readySocket(page);
                await expect(page.locator('#composer')).toHaveAttribute('data-kind','peer');
                await expect(page.locator('#composer')).toHaveAttribute('data-server',item.server);
                await expect(page.locator('.workspace-title')).toHaveText('SameNick');
                await expect(page.locator('#workspace-navigation')).toBeHidden();
                await expect(page.locator('#workspace-members-toggle')).toHaveCount(0);
                const label = page.locator('.workspace-peer-server');
                await expect(label).toBeVisible(); await expect(label).toHaveText(item.label);
                await expect(page.locator('tbody pre')).toContainText(item.marker);
                await expect(page.getByText(cases[1-index].marker,{exact:true})).toHaveCount(0);
                const geometry = await page.locator('.workspace-header').evaluate(node => {
                    const box = element => {const b=element.getBoundingClientRect();return {left:b.left,right:b.right,top:b.top,bottom:b.bottom,width:b.width,height:b.height};};
                    return {width:innerWidth,documentWidth:document.documentElement.scrollWidth,toolbar:box(node),
                        target:box(node.querySelector('.workspace-title')),label:box(node.querySelector('.workspace-context')),
                        text:node.querySelector('.workspace-context').innerText.trim()};
                });
                assert.equal(geometry.toolbar.height,40); assert.equal(geometry.documentWidth,width);
                assert.equal(geometry.text,item.label); displayed.push(geometry.text);
                assert.ok(geometry.target.right<=geometry.label.left && geometry.label.width>0);
                assert.ok(geometry.label.top>=geometry.toolbar.top && geometry.label.bottom<=geometry.toolbar.bottom);
                measurements.push({...geometry,server:item.server});
                await page.screenshot({path:path.join(artifacts,'dm-'+width+'-'+index+'.png')});
                await page.locator('#workspace-details > summary').click();
                await expect(page.locator('.details-content > h3')).toContainText(item.label);
                await expect(page.locator('.details-content > h3')).toContainText('SameNick');
                assert.equal(await page.locator('.details-content').evaluate(node=>node.scrollWidth<=node.clientWidth),true);
                await page.keyboard.press('Escape');
                await expect(page.locator('#workspace-details > summary')).toBeFocused();
            }
            assert.notEqual(displayed[0],displayed[1]);
        }
        fs.writeFileSync(path.join(artifacts,'dm-toolbar-bounds.json'),JSON.stringify(measurements,null,2));
        assert.deepEqual(errors,[]);
        process.stderr.write('PASS: actual two-server same-nick DM context, collapsed navigation, 40px toolbar and full long server label in Details at 280/390px\n');
    } finally {await browser.close();}
})().catch(error=>{console.error(error);process.exitCode=1;});
