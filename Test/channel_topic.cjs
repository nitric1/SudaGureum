const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket, lastFrame, replayFrame} = require('./hold_socket.cjs');

async function run() {
    let bridge = null;
    const browser = await chromium.launch({channel: process.argv[2]});
    try {
        const context = await browser.newContext({ignoreHTTPSErrors: true});
        const page = await context.newPage();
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
        bridge = require('node:readline').createInterface({input: process.stdin});
        const input = bridge[Symbol.asyncIterator]();
        const wire = async () => {
            console.log('controls frames');
            const value = await input.next();
            if(value.done) throw new Error('Fixture bridge ended');
            return JSON.parse(value.value);
        };
        const beforeCancel = await wire();
        await page.getByRole('button', {name: 'Edit topic', exact: true}).click();
        await expect(page.getByLabel('Topic text', {exact: true})).toHaveValue('');
        await page.getByLabel('Topic text', {exact: true}).fill('cancelled text');
        await page.getByRole('button', {name: 'Cancel topic edit', exact: true}).click();
        require('node:assert/strict').deepEqual(await wire(), beforeCancel);
        const other = await page.context().newPage();
        await other.goto(page.url());
        await expect(other.locator('#topic-text')).toHaveText('No topic is set.');
        await page.getByRole('button', {name: 'Edit topic', exact: true}).click();
        await page.getByLabel('Topic text', {exact: true}).fill('two  spaces <b>& 구름');
        await page.getByRole('button', {name: 'Save topic', exact: true}).click();
        await expect(topic).toHaveText('two  spaces <b>& 구름');
        await expect(other.locator('#topic-text')).toHaveText('two  spaces <b>& 구름');
        await expect(topic.locator('*')).toHaveCount(0);
        await page.getByRole('button', {name: 'Edit topic', exact: true}).click();
        await page.getByRole('button', {name: 'Clear topic', exact: true}).click();
        await expect(topic).toHaveText('No topic is set.');
        await expect(other.locator('#topic-text')).toHaveText('No topic is set.');
        const draft = page.locator('#draft');
        await draft.fill('/topic typed  topic');
        await draft.press('Enter');
        await expect(topic).toHaveText('typed  topic');
        await expect(draft).toHaveValue('');
        const beforeLocalRead = await wire();
        await draft.fill('/topic');
        await draft.press('Enter');
        await expect(page.locator('#send-status')).toHaveText('typed  topic');
        require('node:assert/strict').deepEqual(await wire(), beforeLocalRead);
        const frames = await wire();
        require('node:assert/strict').ok(frames.includes('TOPIC #two :two  spaces <b>& 구름'));
        require('node:assert/strict').ok(frames.includes('TOPIC #two :'));
        require('node:assert/strict').ok(frames.includes('TOPIC #two :typed  topic'));
        await other.close();
        await expect(page.locator('tbody tr')).toHaveCount(0);
    } finally {
        bridge?.close();
        await browser.close();
    }
}

run().catch(error => { console.error(error); process.exitCode = 1; });
