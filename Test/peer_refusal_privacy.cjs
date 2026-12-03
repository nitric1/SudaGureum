'use strict';
const assert = require('node:assert/strict');
const {chromium} = require('playwright');
const {expect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');
(async () => {
  const browser = await chromium.launch({channel: process.argv[2]});
  try {
    const context = await browser.newContext({ignoreHTTPSErrors: true});
    const page = await context.newPage(); page.setDefaultTimeout(10000); await watchSocket(page);
    const url = 'https://localhost:44444/history?conversation=' + process.env.SUDA_TEST_PEER;
    await page.goto(url);
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in', exact: true}).click();
    await page.goto(url); await readySocket(page);
    const payload = process.env.SUDA_TEST_TEXT;
    await page.locator('#draft').fill(payload); await page.locator('#send').click();
    const failed = page.locator('tr[data-send-state="failed"]').filter({hasText: payload});
    await expect(failed.getByRole('button', {name: 'Use text as draft'})).toBeVisible();
    await expect(page.locator('#draft')).toHaveValue('');
    await expect(page.locator('#send')).toBeEnabled();
    const requests = await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send'));
    assert.equal(requests.length, 1);
    await page.reload(); await readySocket(page);
    await expect(page.locator('#draft')).toHaveValue('');
    await expect(failed.getByRole('button', {name: 'Use text as draft'})).toBeVisible();
    await failed.getByRole('button', {name: 'Use text as draft'}).click();
    await expect(page.locator('#draft')).toHaveValue(payload);
    assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send').length), 0);
    console.log(JSON.stringify({id: requests[0].params.id}));
  } finally { await browser.close(); }
})().catch(error => {console.error(error);process.exitCode = 1;});
