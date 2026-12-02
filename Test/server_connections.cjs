const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchLiveView} = require('./live_view.cjs');

const origin = 'https://localhost:44444';

async function run() {
    const [channel, server] = process.argv.slice(2);
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const [name, value] = process.env.SUDA_TEST_SESSION.split('=');
        await context.addCookies([{name, value, url: origin, secure: true, httpOnly: true}]);
        const tabs = [await context.newPage(), await context.newPage()];
        const quiet = await Promise.all(tabs.map(watchLiveView));
        const row = tab => tab.locator('#server-list li').filter({has: tab.locator(
            'form[action="/server/connect"] input[name="server"][value="' + server + '"]')});
        for (const tab of tabs) {
            await tab.goto(origin + '/servers');
            await expect(row(tab).locator('[data-connection-status]')).toHaveText('Stopped');
        }
        await Promise.all(quiet.map(check => check()));
        for (const [action, state] of [['Connect', 'Connected'], ['Stop', 'Stopped']]) {
            const url = origin + '/server/' + action.toLowerCase();
            const pending = [];
            // Release both real form submissions together, before either tab can see the first response.
            await context.route(url, route => {
                pending.push(route);
                if (pending.length === 2) return Promise.all(pending.map(request => request.continue()));
            });
            await Promise.all(tabs.map(async tab => {
                const [response] = await Promise.all([
                    tab.waitForResponse(r => r.url() === url && r.request().method() === 'POST', {timeout: 10000}),
                    row(tab).getByRole('button', {name: action, exact: true}).click({timeout: 10000}),
                ]);
                expect(response.status()).toBe(303);
                await expect(row(tab).locator('[data-connection-status]')).toHaveText(state, {timeout: 10000});
            }));
            await context.unroute(url);
            if (action === 'Connect') {
                await tabs[0].goto(origin + '/channels');
                for (const channelName of ['#send', '#private']) {
                    const membership = tabs[0].locator(':is(#channel-list, #workspace-catalog) li').filter({has: tabs[0].getByRole(
                        'link', {name: server + ' / ' + channelName, exact: true})});
                    await expect(membership.locator('[data-membership-channel]')).toHaveText('Joined', {timeout: 10000});
                }
                await quiet[0]();
                await tabs[0].goto(origin + '/servers');
            }
        }
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
