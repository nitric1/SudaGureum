'use strict';
// Controlled browser support; importing exports helpers without launching Playwright.
const assert = require('node:assert/strict');
const PHASES = ['read'];
const origin = 'https://localhost:44444';
const phasesThrough = phase => {
  const index = PHASES.indexOf(phase);
  if (index < 0) throw new Error('Unknown peer phase: ' + phase);
  return PHASES.slice(0, index + 1);
};
const draftKey = identity => 'SudaGureumDraft:0.9:' + JSON.stringify([identity.account, identity.server, identity.kind, identity.conversation]);
const historyUrl = conversation => origin + '/history?' + new URLSearchParams({conversation});
async function storedDraft(page, conversation, kind) {
  return page.evaluate(({conversation, kind}) => {
    const form = document.getElementById('composer');
    const key = 'SudaGureumDraft:0.9:' + JSON.stringify([form.dataset.account, form.dataset.server, kind, conversation]);
    return JSON.parse(sessionStorage.getItem(key));
  }, {conversation, kind});
}
async function atHistory(ctx, conversation) {
  await ctx.page.goto(historyUrl(conversation));
  await ctx.readySocket(ctx.page);
}
async function submit(ctx, text) {
  await ctx.page.locator('#draft').fill(text);
  await ctx.page.locator('#send').click();
}

// PHASE read
async function readCase(ctx) {
  const {page, expect, fixture, peer, channel} = ctx;
  const before = await fixture('unread');
  const text = 'browser private <b>& literal';
  await fixture('dm', 'FirstPeer', text);
  const unread = page.locator('[data-unread-conversation="' + peer + '"]');
  await expect.poll(async () => Number(await unread.getAttribute('data-count'))).toBeGreaterThan(0);
  await page.locator('#peer-list a[href="/history?conversation=' + peer + '"]').click();
  await ctx.readySocket(page);
  await expect(page).toHaveURL(historyUrl(peer));
  const row = page.locator('#history-messages tbody pre').filter({hasText: text});
  await expect(row).toHaveText(text); await expect(row.locator('*')).toHaveCount(0);
  await expect(page.locator('#channel-topic')).toHaveCount(0);
  await expect(page.locator('#channel-members')).toHaveCount(0);
  await expect.poll(async () => (await fixture('unread'))[peer].count).toBe('0');
  assert.deepEqual((await fixture('unread'))[channel], before[channel], 'Private visible-end read changed channel count/position');
}

// COMMON runner
function options(argv) {
  const result = {phase: 'read', browserChannel: 'chrome'};
  for (let index = 0; index < argv.length; index += 2) {
    if (argv[index] === '--phase') result.phase = argv[index + 1];
    else if (argv[index] === '--browser-channel') result.browserChannel = argv[index + 1];
    else throw new Error('Unknown peer browser option: ' + argv[index]);
  }
  phasesThrough(result.phase); return result;
}
async function main(argv = process.argv.slice(2)) {
  const args = options(argv);
  const {chromium} = require('playwright');
  const {expect} = require('playwright/test');
  const helpers = require('./hold_socket.cjs');
  const readline = require('node:readline').createInterface({input: process.stdin});
  const input = readline[Symbol.asyncIterator]();
  const fixture = async (...command) => {
    process.stdout.write(JSON.stringify(command) + '\n');
    const line = await input.next(); if (line.done) throw new Error('Peer browser bridge ended');
    return JSON.parse(line.value);
  };
  const browser = await chromium.launch({channel: args.browserChannel});
  try {
    const context = await browser.newContext({ignoreHTTPSErrors: true});
    const page = await context.newPage(); await helpers.watchSocket(page);
    await page.goto(origin + '/channels');
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in', exact: true}).click();
    await page.goto(origin + '/channels');
    await helpers.readySocket(page, 'account.open');
    const ctx = {page, expect, fixture, peer: process.env.SUDA_TEST_PEER, channel: process.env.SUDA_TEST_CHANNEL, ...helpers};
    const cases = {read: readCase, reply: typeof replyCase === 'undefined' ? null : replyCase, query: typeof queryCase === 'undefined' ? null : queryCase, member: typeof memberCase === 'undefined' ? null : memberCase, msg: typeof msgCase === 'undefined' ? null : msgCase};
    for (const phase of phasesThrough(args.phase)) await cases[phase](ctx);
  } finally {readline.close(); await browser.close();}
}
module.exports = {PHASES, phasesThrough, draftKey, historyUrl, options, main};
if (require.main === module) main().catch(error => {console.error(error);process.exitCode = 1;});
