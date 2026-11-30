const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket, lastFrame, replayFrame} = require('./hold_socket.cjs');

async function run() {
    const browser = await chromium.launch({channel: process.argv[2]});
    try {
        const page = await browser.newPage({ignoreHTTPSErrors: true});
        await watchSocket(page);
        await page.goto('https://localhost:44444/channels');
        await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
        await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
        await page.getByRole('button', {name: 'Sign in'}).click();
        const channel = name => page.locator('#channel-list a').filter({hasText: name});
        await channel('#send').click();
        const status = page.locator('#topic-status'), topic = page.locator('#topic-text');
        await expect(status).toHaveText('Waiting for topic from IRC.');
        await readySocket(page);
        console.log('initial topic');
        await expect(topic).toHaveText('<em>literal & topic</em>', {timeout: 10000});
        await expect(status).toHaveText('Current topic.');
        await expect(topic.locator('*')).toHaveCount(0);

        const oldTopic = await lastFrame(page, 'conversation.batch');
        await channel('#two').click();
        await readySocket(page);
        await expect(topic).toHaveText('Second channel');
        await replayFrame(page, oldTopic);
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
