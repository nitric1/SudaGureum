const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const [channel, a, b, scenario] = process.argv.slice(2);
    const browser = await chromium.launch({channel});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const view = await context.newPage();
        await view.goto('https://localhost:44444/servers');
        await view.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await view.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await view.getByRole('button', {name: 'Sign in'}).click();
        await view.goto('https://localhost:44444/servers');
        const control = await context.newPage();
        await control.goto(view.url());
        const row = (tab, key) => tab.locator('#server-list li').filter({has: tab.locator(
            'form[action="/server/rename"] input[name="server"][value="' + key + '"]')});
        const aView = row(view, a);
        const aControl = row(control, a);
        const label = aView.locator('[data-connection-status]');
        const retry = aView.getByRole('button', {name: 'Retry', exact: true});
        if (scenario === 'transitions') {
            const diagnostic = aView.locator('[data-connection-diagnostic]');
            const healthy = row(view, b);
            await view.bringToFront();
            for (const [status, next] of [['Connecting', 'connecting'], ['Connected', 'connected'],
                                         ['Waiting to retry', 'waiting'], ['Needs attention', null]]) {
                await expect(label).toHaveText(status, {timeout: 15000});
                await expect(healthy.locator('[data-connection-status]')).toHaveText('Connected');
                await expect(healthy.locator('[data-connection-diagnostic]')).toHaveText('');
                if (status === 'Waiting to retry') {
                    await expect(diagnostic).toContainText(/retrying automatically/i);
                    await expect(retry).toBeVisible();
                } else if (status === 'Needs attention') {
                    await expect(diagnostic).toContainText(/TLS certificate verification failed/i);
                    await expect(retry).toBeVisible();
                } else {
                    await expect(retry).toBeHidden();
                }
                if (next) console.log(next);
            }
            return;
        }
        const failure = aView.locator('form[action="/server/retry"] [name="retry_token"]');
        const draft = aView.locator('form[action="/server/edit"] [name="nickname"]');
        await expect(label).toHaveText('Needs attention');
        await expect(retry).toBeVisible();
        const previousFailure = await failure.inputValue();
        await expect(aView.locator('[data-connection-diagnostic]')).toContainText(/nick/i);
        await draft.fill('unsaved draft');
        await aControl.getByRole('button', {name: 'Stop', exact: true}).click();
        await view.bringToFront();
        await expect(label).toHaveText('Stopped', {timeout: 10000});
        await expect(retry).toBeHidden();
        await aControl.getByRole('button', {name: 'Connect', exact: true}).click();
        await view.bringToFront();
        await expect(label).toHaveText('Needs attention', {timeout: 10000});
        await expect(retry).toBeVisible();
        await expect(failure).not.toHaveValue(previousFailure);
        await expect(row(view, b).locator('[data-connection-status]')).toHaveText('Connected');
        await expect(draft).toHaveValue('unsaved draft');
        await expect(draft).toBeFocused();
        await view.goto('https://localhost:44444/channels');
        const member = view.locator(':is(#channel-list, #workspace-catalog) li').filter({has: view.getByRole('link', {name: 'Network B / #dev', exact: true})})
            .locator('[data-membership-channel]');
        await expect(member).toHaveText('Joined');
        for (const [action, expected] of [['Stop', 'Server stopped'], ['Connect', 'Joined']]) {
            await row(control, b).getByRole('button', {name: action, exact: true}).click();
            await view.bringToFront();
            await expect(member).toHaveText(expected, {timeout: 10000});
        }
        console.log('PASS: two tabs update the affected profile status and preserve unsaved settings');
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
