const {chromium} = require('playwright');
const {expect} = require('playwright/test');

async function run() {
    const browser = await chromium.launch({channel: process.argv[2]});
    try {
        const page = await browser.newPage({ignoreHTTPSErrors: true});
        await page.goto('https://localhost:44444/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        const channel = name => page.locator('#channel-list a').filter({hasText: name});
        await channel('#send').click();
        const status = page.locator('#topic-status'), topic = page.locator('#topic-text');
        await expect(status).toHaveText('Waiting for topic from IRC.');
        console.log('initial topic');
        await expect(topic).toHaveText('<em>literal & topic</em>', {timeout: 10000});
        await expect(status).toHaveText('Current topic.');
        await expect(topic.locator('*')).toHaveCount(0);

        // Capture a real poll for the old channel before opening the second one.
        const first = new URL(page.url()).searchParams.get('channel');
        let release, captured = false;
        const hold = new Promise(resolve => { release = resolve; });
        const matchesFirst = url => url.pathname === '/updates' && url.searchParams.get('channel') === first;
        await page.route(matchesFirst, async route => {
            const response = await route.fetch();
            captured = true;
            await hold;
            await route.fulfill({response});
        }, {times: 1});
        try {
            await expect.poll(() => captured, {timeout: 10000}).toBe(true);
            await channel('#two').click();
            await expect(topic).toHaveText('Second channel');
        } finally {
            release();
        }
        await page.waitForResponse(response => {
            const url = new URL(response.url());
            return url.pathname === '/updates' && url.searchParams.get('channel') !== first;
        });
        await expect(topic).toHaveText('Second channel');
        console.log('change topic');
        await expect(topic).toHaveText('<strong>live & literal</strong>', {timeout: 10000});
        await expect(topic.locator('*')).toHaveCount(0);
        console.log('clear topic');
        await expect(topic).toHaveText('No topic is set.', {timeout: 10000});
        await expect(status).toHaveText('Current topic.');
        await expect(page.locator('tbody tr')).toHaveCount(0);
    } finally {
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
