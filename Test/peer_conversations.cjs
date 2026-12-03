const {openMemberActions} = require('./member_actions.cjs');
const {openDetails} = require('./history_view.cjs');
'use strict';
// Controlled browser support; importing exports helpers without launching Playwright.
const assert = require('node:assert/strict');
const PHASES = ['read', 'reply', 'query', 'member', 'msg'];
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
  await page.locator(':is(#peer-list, #workspace-catalog) a[href="/history?conversation=' + peer + '"]').click();
  await ctx.readySocket(page);
  await expect(page).toHaveURL(historyUrl(peer));
  const row = page.locator('#history-messages tbody pre').filter({hasText: text});
  await expect(row).toHaveText(text); await expect(row.locator('*')).toHaveCount(0);
  await expect(page.locator('#channel-topic')).toHaveCount(0);
  await expect(page.locator('#channel-members')).toHaveCount(0);
  await expect.poll(async () => (await fixture('unread'))[peer].count).toBe('0');
  assert.deepEqual((await fixture('unread'))[channel], before[channel], 'Private visible-end read changed channel count/position');
}

// PHASE reply
async function replyCase(ctx) {
  const {page, expect, fixture} = ctx;
  await atHistory(ctx, ctx.peer);
  await expect(page.locator('#send')).toBeEnabled();
  await submit(ctx, 'browser private reply once');
  await fixture('once', 'FirstPeer', 'browser private reply once');
  await expect(page.locator('#history-messages tbody pre').filter({hasText: 'browser private reply once'})).toHaveCount(1);
  await submit(ctx, '/me browser waves');
  await fixture('once', 'FirstPeer', '\x01ACTION browser waves\x01');
  await expect(page.locator('#history-messages tbody em').filter({hasText: '* Collector browser waves'})).toHaveCount(1);
  const held = await ctx.holdSocketFrame(page, 'submission.send');
  await submit(ctx, 'browser lost private response'); await held.ready();
  const saved = await storedDraft(page, ctx.peer, 'peer');
  assert.equal(saved.pending.conversation, ctx.peer); assert.equal(saved.pending.operation, 'submission.send');
  await fixture('once', 'FirstPeer', 'browser lost private response');
  await page.locator('#draft').fill('newer private draft');
  await page.reload(); await ctx.readySocket(page);
  await expect(page.locator('#send')).toBeEnabled();
  await expect(page.locator('#draft')).toHaveValue('newer private draft');
  await expect.poll(() => page.evaluate(id => window.socketProbe.requests.some(request => request.op === 'submission.get' && request.params.id === id), saved.pending.id)).toBe(true);
  assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send').length), 0);
  await fixture('once', 'FirstPeer', 'browser lost private response');
  await atHistory(ctx, ctx.channel);
  const channelHeld = await ctx.holdSocketFrame(page, 'submission.send');
  await submit(ctx, 'browser lost channel response'); await channelHeld.ready();
  const channelSaved = await storedDraft(page, ctx.channel, 'channel');
  await fixture('once', '#send', 'browser lost channel response');
  await page.locator('#draft').fill('newer channel draft');
  await page.reload(); await ctx.readySocket(page);
  await expect(page.locator('#send')).toBeEnabled();
  await expect(page.locator('#draft')).toHaveValue('newer channel draft');
  await expect.poll(() => page.evaluate(id => window.socketProbe.requests.some(request => request.op === 'submission.get' && request.params.id === id), channelSaved.pending.id)).toBe(true);
  assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send').length), 0);
  await fixture('once', '#send', 'browser lost channel response');
}

// PHASE query
async function queryCase(ctx) {
  const {page, expect, fixture} = ctx;
  await atHistory(ctx, ctx.channel);
  const before = await fixture('checkpoint');
  const held = await ctx.holdSocketFrame(page, 'peer.ensure');
  await openDetails(page);
  await page.locator('#peer-query input[name="nickname"]').fill('BrowserQuery');
  await page.getByRole('button', {name: 'Open private conversation', exact: true}).click();
  await held.ready();
  const request = await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'peer.ensure').at(-1));
  assert.deepEqual(Object.keys(request.params).sort(), ['generation', 'nickname', 'server']);
  assert.equal(request.params.nickname, 'BrowserQuery');
  const opened = (await ctx.lastFrame(page, 'peer.ensure')).data;
  assert.equal(opened.kind, 'peer');
  await held.release(); await expect(page).toHaveURL(historyUrl(opened.conversation)); await ctx.readySocket(page);
  await expect(page.locator('#history-messages tbody tr')).toHaveCount(0);
  await atHistory(ctx, ctx.channel);
  await submit(ctx, '/query BrowserQuery');
  await expect(page).toHaveURL(historyUrl(opened.conversation)); await ctx.readySocket(page);
  await fixture('no-actions', before);
}

// PHASE member
async function memberCase(ctx) {
  const {page, expect, fixture} = ctx;
  await atHistory(ctx, ctx.channel);
  await fixture('names', ['Collector', 'Peer']);
  const row = nickname => page.locator('.member-row').filter({has: page.locator('.member-nickname', {hasText: new RegExp('^' + nickname + '$')})});
  const message = nickname => row(nickname).getByRole('menuitem', {name: 'Message ' + nickname, exact: true});
  await openMemberActions(page, 'Peer');
  await expect(message('Peer')).toBeEnabled();
  const before = await fixture('checkpoint');
  const held = await ctx.holdSocketRequest(page, 'peer.ensure');
  await openMemberActions(page, 'Peer');
  await message('Peer').click(); const request = await held.ready();
  assert.deepEqual(Object.keys(request.params).sort(), ['channel', 'generation', 'member', 'membership', 'server']);
  await fixture('rename', 'Peer', 'MovedPeer');
  await expect(row('Peer')).toHaveCount(0);
  await held.release();
  await expect(page).toHaveURL(historyUrl(ctx.channel));
  await expect(page.locator('#send-status')).toContainText(/stale|changed|current/i);
  await expect(page.locator('#send-status')).toBeVisible();
  await fixture('no-actions', before);
  await fixture('rename', 'MovedPeer', 'Peer');
  await openMemberActions(page, 'Peer');
  await expect(message('Peer')).toBeEnabled();
  await openMemberActions(page, 'Peer');
  await message('Peer').click();
  await expect(page).not.toHaveURL(historyUrl(ctx.channel)); await ctx.readySocket(page);
  await expect(page.locator('#composer')).toHaveAttribute('data-kind', 'peer');
  await fixture('no-actions', before);
}

// PHASE msg
async function msgCase(ctx) {
  const {page, expect, fixture} = ctx;
  await atHistory(ctx, ctx.peer);
  await page.locator('#draft').fill('destination draft stays');
  await atHistory(ctx, ctx.channel);
  const sent = await ctx.holdSocketRequest(page, 'submission.send');
  const reply = await ctx.holdSocketFrame(page, 'submission.send');
  await submit(ctx, '/msg FirstPeer /literal  browser private');
  const request = await sent.ready();
  assert.equal(request.op, 'submission.send'); assert.equal(request.params.conversation, ctx.peer);
  assert.equal(request.params.text, '/literal  browser private');
  const historyRow = page.locator('tr[data-submission-id="' + request.params.id + '"]');
  await expect(historyRow).toHaveCount(0);
  const source = await storedDraft(page, ctx.channel, 'channel');
  const destination = await storedDraft(page, ctx.peer, 'peer');
  assert.equal(source.pending.conversation, ctx.peer); assert.equal(source.pending.id, request.params.id);
  assert.equal(source.pending.text, '/msg FirstPeer /literal  browser private');
  assert.equal(source.draft, '');
  await expect(page.locator('#draft')).toHaveValue('');
  assert.equal(destination.pending.conversation, ctx.peer); assert.equal(destination.pending.id, request.params.id);
  assert.equal(destination.draft, 'destination draft stays');
  await expect(page.locator('#pending-destination')).toHaveAttribute('href', '/history?conversation=' + ctx.peer);
  await sent.release(); await reply.ready();
  await fixture('once', 'FirstPeer', '/literal  browser private');
  await page.reload(); await ctx.readySocket(page);
  await expect(page.locator('#pending-destination')).toBeVisible();
  await page.locator('#pending-destination').click(); await ctx.readySocket(page);
  await expect(page).toHaveURL(historyUrl(ctx.peer));
  await expect(page.locator('#draft')).toHaveValue('destination draft stays');
  await expect(page.locator('#history-messages tbody pre').filter({hasText: '/literal  browser private'})).toHaveCount(1);
  await expect(historyRow).toHaveAttribute('data-send-state', 'sent');
  await expect(historyRow).toHaveAttribute('data-archive-id', /^[1-9][0-9]*$/);
  assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send').length), 0);
  await fixture('once', 'FirstPeer', '/literal  browser private');
  await atHistory(ctx, ctx.channel);
  const reconnectHeld = await ctx.holdSocketFrame(page, 'submission.send');
  await submit(ctx, '/msg FirstPeer ordinary reconnect private'); await reconnectHeld.ready();
  const reconnectSaved = await storedDraft(page, ctx.channel, 'channel');
  await fixture('once', 'FirstPeer', 'ordinary reconnect private');
  await page.locator('#draft').fill('newer source draft after Msg');
  const sockets = await page.evaluate(() => {
    const count = window.socketProbe.connections.length;
    window.socketProbe.connections.at(-1).close();
    return count;
  });
  await expect.poll(() => page.evaluate(() => window.socketProbe.connections.length)).toBeGreaterThan(sockets);
  await expect(page.locator('#send')).toBeEnabled();
  await expect(page.locator('#draft')).toHaveValue('newer source draft after Msg');
  await expect.poll(() => page.evaluate(({id, destination}) => window.socketProbe.requests.some(request =>
    request.op === 'submission.get' && request.params.id === id && request.params.conversation === destination),
    {id: reconnectSaved.pending.id, destination: ctx.peer})).toBe(true);
  assert.equal((await storedDraft(page, ctx.channel, 'channel')).pending, null);
  assert.equal((await storedDraft(page, ctx.peer, 'peer')).draft, 'destination draft stays');
  assert.equal((await storedDraft(page, ctx.peer, 'peer')).pending, null);
  await expect(page).toHaveURL(historyUrl(ctx.channel));
  assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send').length), 1);
  await fixture('once', 'FirstPeer', 'ordinary reconnect private');

  // An edit during peer creation owns the draft even when its text is identical.
  const nextEnsure = await ctx.holdSocketFrame(page, 'peer.ensure');
  const nextSent = await ctx.holdSocketRequest(page, 'submission.send');
  const nextText = '/msg FirstPeer consecutive source private';
  const draft = page.locator('#draft');
  await submit(ctx, nextText); await nextEnsure.ready();
  await expect(draft).toHaveValue(nextText);
  const ensures = () => page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'peer.ensure').length);
  const ensureCount = await ensures();
  await page.locator('#composer').evaluate(form => form.requestSubmit());
  assert.equal(await ensures(), ensureCount);
  await draft.fill('newer source after consecutive Msg'); await draft.fill(nextText);
  await nextEnsure.release();
  const nextRequest = await nextSent.ready();
  assert.notEqual(nextRequest.params.id, reconnectSaved.pending.id);
  assert.equal(nextRequest.params.conversation, ctx.peer);
  await expect(draft).toHaveValue(nextText);
  const firstLookup = await ctx.holdSocketFrame(page, 'submission.get');
  await nextSent.release(); await firstLookup.ready();
  await page.evaluate(() => { window.socketProbe.hold.frame.data.feedback_pending = true; });
  await firstLookup.release();
  await expect(page.locator('#send')).toBeEnabled();
  assert.ok(await page.evaluate(id => window.socketProbe.requests.filter(request =>
    request.op === 'submission.get' && request.params.id === id).length >= 2, nextRequest.params.id));
  await expect(page).toHaveURL(historyUrl(ctx.channel));
  await expect(draft).toHaveValue(nextText);
  assert.equal((await storedDraft(page, ctx.channel, 'channel')).pending, null);
  assert.equal((await storedDraft(page, ctx.peer, 'peer')).pending, null);
  assert.equal((await storedDraft(page, ctx.peer, 'peer')).draft, 'destination draft stays');
  assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send').length), 2);
  await fixture('once', 'FirstPeer', 'consecutive source private');

  // Equal text is still a pre-existing destination draft, not text owned by /msg.
  await atHistory(ctx, ctx.peer);
  await page.locator('#draft').fill('equal saved private draft');
  await atHistory(ctx, ctx.channel);
  const equalSent = await ctx.holdSocketRequest(page, 'submission.send');
  const equalReply = await ctx.holdSocketFrame(page, 'submission.send');
  await submit(ctx, '/msg FirstPeer equal saved private draft');
  const equalRequest = await equalSent.ready();
  assert.equal(equalRequest.params.conversation, ctx.peer);
  await page.locator('#draft').fill('newer source after equal Msg');
  await equalSent.release(); await equalReply.ready();
  await expect(page).toHaveURL(historyUrl(ctx.channel));
  await expect(page.locator('#draft')).toHaveValue('newer source after equal Msg');
  // Leave the send result held: the destination must recover it without clearing its equal draft.
  await atHistory(ctx, ctx.peer);
  await expect(page.locator('#send')).toBeEnabled();
  await expect(page.locator('#draft')).toHaveValue('equal saved private draft');
  assert.equal((await storedDraft(page, ctx.peer, 'peer')).pending, null);
  assert.equal((await storedDraft(page, ctx.channel, 'channel')).pending, null);
  assert.equal((await storedDraft(page, ctx.channel, 'channel')).draft, 'newer source after equal Msg');
  assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send').length), 0);
  await fixture('once', 'FirstPeer', 'equal saved private draft');


  // Dropping a held outgoing request leaves no server reservation in either recovery view.
  for (const view of ['source', 'destination']) {
    const body = 'absent private reservation ' + view;
    const destinationDraft = view === 'source' ? body : '';
    await atHistory(ctx, ctx.peer); await draft.fill(destinationDraft);
    await atHistory(ctx, ctx.channel);
    const before = await fixture('checkpoint');
    const unsent = await ctx.holdSocketRequest(page, 'submission.send');
    const original = '/MsG FirstPeer ' + body;
    await submit(ctx, original); const reservation = await unsent.ready();
    await expect(draft).toHaveValue('');
    // Do not release: navigation discards the browser-held command before it reaches the server.
    await atHistory(ctx, view === 'source' ? ctx.channel : ctx.peer);
    await expect(page.locator('#send')).toBeEnabled();
    assert.equal((await storedDraft(page, ctx.channel, 'channel')).pending, null);
    assert.equal((await storedDraft(page, ctx.peer, 'peer')).pending, null);
    assert.equal((await storedDraft(page, ctx.channel, 'channel')).draft, '');
    assert.equal((await storedDraft(page, ctx.peer, 'peer')).draft, destinationDraft);
    if (view === 'source') {
      await expect(draft).toHaveValue('');
      await page.locator('#recover-attempt').click();
      await expect(draft).toHaveValue(original);
    } else {
      await expect(draft).toHaveValue('');
      await page.locator('tr[data-submission-id="' + reservation.params.id + '"]').getByRole('button', {name: 'Use text as draft'}).click();
      await expect(draft).toHaveValue(body);
    }
    assert.equal((await storedDraft(page, ctx.channel, 'channel')).lastAttempt.id, reservation.params.id);
    assert.equal((await storedDraft(page, ctx.peer, 'peer')).lastAttempt.id, reservation.params.id);
    assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'submission.send').length), 0);
    await fixture('no-actions', before);

    // A new intent to the same peer succeeds immediately, with a new ID and one IRC write.
    if (view === 'destination') await atHistory(ctx, ctx.channel);
    const next = await ctx.holdSocketRequest(page, 'submission.send');
    const nextResult = await ctx.holdSocketFrame(page, 'submission.send');
    const nextBody = 'after absent private ' + view;
    await submit(ctx, '/msg FirstPeer ' + nextBody); const request = await next.ready();
    assert.notEqual(request.params.id, reservation.params.id);
    await page.locator('#draft').fill('newer after absence ' + view);
    await next.release(); await nextResult.ready(); await nextResult.release();
    await expect(page.locator('#send')).toBeEnabled();
    await expect(page).toHaveURL(historyUrl(ctx.channel));
    await expect(page.locator('#draft')).toHaveValue('newer after absence ' + view);
    assert.equal((await storedDraft(page, ctx.channel, 'channel')).pending, null);
    assert.equal((await storedDraft(page, ctx.peer, 'peer')).pending, null);
    assert.equal((await storedDraft(page, ctx.peer, 'peer')).draft, body);
    await fixture('once', 'FirstPeer', nextBody);
  }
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
    const page = await context.newPage(); page.setDefaultTimeout(10000); await helpers.watchSocket(page);
    await page.goto(origin + '/channels');
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in', exact: true}).click();
    await page.goto(origin + '/channels');
    await helpers.readySocket(page, 'account.open');
    const ctx = {page, expect, fixture, peer: process.env.SUDA_TEST_PEER, channel: process.env.SUDA_TEST_CHANNEL, ...helpers};
    const cases = {read: readCase, reply: typeof replyCase === 'undefined' ? null : replyCase, query: typeof queryCase === 'undefined' ? null : queryCase, member: typeof memberCase === 'undefined' ? null : memberCase, msg: typeof msgCase === 'undefined' ? null : msgCase};
    for (const phase of phasesThrough(args.phase)) { console.error('Starting browser phase ' + phase); await cases[phase](ctx); console.error('Passed browser phase ' + phase); }
  } finally {readline.close(); await browser.close();}
}
module.exports = {PHASES, phasesThrough, draftKey, historyUrl, options, main};
if (require.main === module) main().catch(error => {console.error(error);process.exitCode = 1;});
