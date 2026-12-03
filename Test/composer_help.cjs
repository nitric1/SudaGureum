'use strict';

const assert = require('node:assert/strict');
const readline = require('node:readline');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {holdSocketRequest, replayFrame, watchSocket} = require('./hold_socket.cjs');
const {openDetails} = require('./history_view.cjs');

const expect = baseExpect.configure({timeout: 15000});
const lines = readline.createInterface({input: process.stdin});
const input = lines[Symbol.asyncIterator]();
async function fixture(operation, ...args) {
  process.stdout.write(JSON.stringify([operation, ...args]) + '\n');
  const next = await input.next();
  assert.ok(!next.done);
  return JSON.parse(next.value);
}

const commands = ['query', 'msg', 'notice', 'nick', 'away', 'me', 'topic', 'mode', 'invite', 'kick',
  'join', 'part', 'whois', 'names', 'help', '//'];

async function savedDraft(page) {
  return page.evaluate(() => {
    const form = document.getElementById('composer'), {account, server, kind} = form.dataset;
    const key = 'SudaGureumDraft:0.9:' + JSON.stringify([account, server, kind, form.elements.conversation.value]);
    return JSON.parse(sessionStorage.getItem(key));
  });
}

async function run() {
  const browser = await chromium.launch({channel: process.argv[2]});
  try {
    const page = await browser.newPage({ignoreHTTPSErrors: true});
    const errors = [], http = [];
    page.on('pageerror', error => errors.push(error.message));
    page.on('request', request => http.push([request.method(), request.url()]));
    await watchSocket(page);
    await page.goto('https://localhost:44444/history');
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password').fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in'}).click();

    const draft = page.locator('#draft'), send = page.locator('#send'), feedback = page.locator('#send-status');
    const help = page.getByRole('dialog', {name: 'Composer commands'});
    const heading = help.getByRole('heading', {name: 'Composer commands', exact: true});
    const entries = help.locator('[data-command]:visible');
    const entry = name => help.locator('[data-command="' + name + '"]');
    const closeButton = help.getByRole('button', {name: 'Close help'});
    const submit = async (text, trigger = 'Enter') => {
      await draft.fill(text);
      await expect(send).toBeEnabled();
      if (trigger === 'Enter') await draft.press('Enter'); else await send.click();
    };
    const close = async (trigger = 'Escape') => {
      if (trigger === 'Escape') await page.keyboard.press('Escape');
      else {
        await page.keyboard.press('Tab');
        await expect(help.getByRole('link', {name: 'Channels'})).toBeFocused();
        await page.keyboard.press('Tab');
        await expect(closeButton).toBeFocused();
        await page.keyboard.press('Enter');
      }
      await expect(help).toBeHidden();
    };
    const snapshot = async ({reconnecting = false} = {}) => ({
      native: await fixture('snapshot'),
      http: http.filter(([method, url]) => !reconnecting || method !== "GET" || new URL(url).pathname !== "/session"),
      browser: await page.evaluate(() => ({
        requests: window.socketProbe.requests,
        rows: [...document.querySelectorAll('#history-messages tbody tr')].map(row => row.outerHTML),
        url: location.href
      }))
    });
    await expect(send).toBeEnabled();
    await expect(page.locator('#members-list')).toContainText('Alpha');
    const channelUrl = page.url();

    const initial = await snapshot();
    await submit('/HeLp', 'button');
    await expect(help).toBeVisible();
    await expect(heading).toBeFocused();
    assert.deepEqual(await entries.evaluateAll(items => items.map(item => item.dataset.command)), commands);
    await expect(entry('names')).toContainText('Available here.');
    await expect(entry('join')).toContainText('protected Join or Retry form');
    await expect(entry('kick')).toContainText('explicit confirmation');
    await expect(entry('notice')).toContainText('Available here.');
    await expect(draft).toHaveValue('');
    await close('button');
    await expect(draft).toBeFocused();

    for (const [i, name] of commands.entries()) {
      const spelling = i % 2 === 0 && name !== '//' ? '/' + name.toUpperCase() : name;
      await submit('/help ' + spelling, i % 2 ? 'button' : 'Enter');
      await expect(entries).toHaveCount(1);
      await expect(entry(name)).toBeVisible();
      await expect(heading).toBeFocused();
      await expect(draft).toHaveValue('');
      await close();
      await expect(draft).toBeFocused();
    }
    for (const [text, message] of [
      ['/help missing', /Unknown command/], ['/help /help extra', /one command name/],
      ['/help /', /one command name/], ['/help ///', /one command name/]
    ]) {
      await submit(text, text.endsWith('extra') ? 'button' : 'Enter');
      await expect(feedback).toContainText(message);
      await expect(help).toBeHidden();
      await expect(draft).toHaveValue(text);
    }
    assert.deepEqual(await snapshot(), initial, 'Help changed the history or sent a request, including a read acknowledgement.');

    await openDetails(page);
    const referenceButton = page.getByRole('button', {name: 'Composer commands'});
    await referenceButton.focus();
    await page.keyboard.press('Enter');
    await expect(entries).toHaveCount(commands.length);
    await close();
    await expect(referenceButton).toBeFocused();
    await page.keyboard.press('Escape');

    const noScripts = await browser.newContext({javaScriptEnabled: false, ignoreHTTPSErrors: true,
      storageState: await page.context().storageState()});
    try {
      const readOnly = await noScripts.newPage();
      await readOnly.goto(channelUrl);
      await openDetails(readOnly);
      await expect(readOnly.locator('#command-reference')).toBeVisible();
      await expect(readOnly.locator('#command-reference [data-command]')).toHaveCount(commands.length);
      await expect(readOnly.locator('#send')).toBeDisabled();
    } finally { await noScripts.close(); }

    await submit('/me refused action');
    const history = page.locator('#history-messages');
    await expect(history.locator('.submission-detail').filter({hasText: 'Action refused'})).toHaveCount(1);
    const held = await holdSocketRequest(page, 'submission.send');
    await submit('//nick Alice');
    const attempt = await held.ready();
    const pending = await savedDraft(page);
    assert.equal(pending.pending.id, attempt.params.id);
    assert.equal(pending.pending.text, '//nick Alice');
    assert.equal(pending.lastAttempt.text, '/me refused action');
    await expect(send).toBeDisabled();
    const beforePendingHelp = await snapshot();
    await submit('/names');
    await expect(page.locator('#members-heading')).toBeFocused();
    await submit('/help /join', 'button');
    await expect(entry('join')).toBeVisible();
    await expect(entry('join').locator('.command-availability')).toHaveText('Available here.');
    const account = await page.evaluate(() => window.SudaLive.accountSnapshot);
    const setChannelTypes = types => page.evaluate(({account, types}) => {
      const serverKey = document.getElementById('composer').dataset.server;
      account.state.servers.find(server => server.key === serverKey).connection.channel_types = types;
      document.dispatchEvent(new CustomEvent('sudagureum:account', {detail: account}));
    }, {account, types});
    await setChannelTypes(null);
    await expect(entry('join').locator('.command-availability')).toContainText('Wait for this IRC server’s channel types');
    await setChannelTypes('');
    await expect(entry('join').locator('.command-availability')).toHaveText('This IRC server has no accepted channel prefixes.');
    await page.evaluate(account => document.dispatchEvent(new CustomEvent('sudagureum:account', {detail: account})), account);
    await expect(entry('join').locator('.command-availability')).toHaveText('Available here.');
    await expect(draft).toHaveValue('');
    await close();
    await submit('/help whois');
    await expect(entry('whois').locator('.command-availability')).toHaveText('Available here.');
    await close();
    await submit('/help unknown');
    await expect(feedback).toContainText('Unknown command');
    await expect(draft).toHaveValue('/help unknown');
    // A newer edit during the synchronous focus change has a new revision.
    await page.evaluate(() => document.getElementById('command-help-title').addEventListener('focus', () => {
      const field = document.getElementById('draft');
      field.value = 'newer edit';
      field.dispatchEvent(new Event('input', {bubbles: true}));
    }, {once: true}));
    await submit('/help');
    await expect(help).toBeVisible();
    await close();
    await expect(draft).toHaveValue('newer edit');
    const afterPendingHelp = await savedDraft(page);
    assert.deepEqual(afterPendingHelp.pending, pending.pending);
    assert.deepEqual(afterPendingHelp.lastAttempt, pending.lastAttempt);
    assert.deepEqual(await snapshot(), beforePendingHelp, 'Help dispatched or settled the held send.');
    await held.release();
    const failed = history.locator('tr[data-submission-id="' + attempt.params.id + '"]');
    await expect(failed.locator('.submission-detail')).toContainText('Action refused');
    await expect(draft).toHaveValue('newer edit');
    await failed.getByRole('button', {name: 'Use text as draft'}).click();
    await expect(draft).toHaveValue('//nick Alice');
    assert.equal((await fixture('snapshot')).frames.filter(frame => frame === 'PRIVMSG #send :/nick Alice').length, 1);

    const leaveForm = page.locator('#leave-channel');
    await submit('/help part');
    await expect(entry('part').locator('.command-availability')).toHaveText('Available for the saved membership.');
    await close();
    const staleRevision = await leaveForm.getAttribute('data-membership-revision');
    assert.ok(staleRevision);
    const delayedTopic = 'Topic from the delayed membership batch';
    await page.evaluate(topic => {
      const socket = window.socketProbe.connections.at(-1), onMessage = socket.onmessage;
      socket.onmessage = event => {
        const frame = JSON.parse(event.data);
        if (frame.event !== 'conversation.batch' || frame.data.state.topic.text !== topic)
          return onMessage.call(socket, event);
        window.delayedPartBatch = frame;
        socket.onmessage = onMessage;
      };
    }, delayedTopic);
    await fixture('part-revision-batch', delayedTopic);
    const delayedBatch = await page.waitForFunction(() => window.delayedPartBatch).then(handle => handle.jsonValue());
    assert.equal(delayedBatch.data.state.membership.membership_revision, staleRevision);
    await expect(page.locator('#workspace-topic')).not.toHaveText(delayedTopic);

    const partPosts = () => http.filter(([method, url]) => method === 'POST' && new URL(url).pathname === '/part').length;
    const previousPosts = partPosts();
    await page.route('**/part', route => route.fulfill({status: 409}), {times: 1});
    await submit('/part');
    await expect(feedback).toContainText('The saved channel membership has changed.');
    await expect(leaveForm).not.toHaveAttribute('hidden', '');
    await expect(leaveForm).not.toHaveAttribute('data-membership-revision', /.+/);
    assert.equal(partPosts(), previousPosts + 1);

    await replayFrame(page, delayedBatch);
    await expect(page.locator('#workspace-topic')).toHaveText(delayedTopic);
    await expect(leaveForm).not.toHaveAttribute('data-membership-revision', /.+/);
    await submit('/help part');
    await expect(entry('part').locator('.command-availability')).toHaveText('Refresh the channel before leaving.');
    await close();
    await submit('/part');
    await expect(feedback).toHaveText('Refresh the channel before leaving.');
    assert.equal(partPosts(), previousPosts + 1, 'The retired revision must not send a second PART request.');

    // Submit the actual forms without navigating away from the page that retired the old revision.
    const postForm = async form => {
      const {url, fields} = await form.evaluate(element => ({
        url: element.action, fields: Object.fromEntries(new FormData(element))
      }));
      const response = await page.request.post(url, {form: fields, maxRedirects: 0});
      assert.equal(response.status(), 303);
    };
    await postForm(leaveForm);
    const rejoinForm = page.locator('#rejoin-channel');
    await expect(rejoinForm).not.toHaveAttribute('hidden', '');
    await postForm(rejoinForm);
    await expect.poll(async () => {
      const revision = await leaveForm.getAttribute('data-membership-revision');
      return Boolean(revision && revision !== staleRevision);
    }).toBe(true);
    await expect(page.locator('#membership-status')).toHaveText('Joined');
    await submit('/help part');
    await expect(entry('part').locator('.command-availability')).toHaveText('Available for the saved membership.');
    await close();

    await submit('/query Peer');
    await expect(page.locator('#composer')).toHaveAttribute('data-kind', 'peer');
    const peerUrl = page.url();
    await page.goto(channelUrl);
    await expect(send).toBeEnabled();
    await openDetails(page);
    await page.getByRole('button', {name: 'Leave channel', exact: true}).click();
    await expect(page.locator('#composer-notices').getByRole('button', {name: 'Rejoin channel'})).toBeVisible();
    await expect(send).toBeDisabled();
    const archived = await snapshot();
    await submit('/help part');
    await expect(entry('part')).toContainText('No membership to leave');
    await close();
    assert.deepEqual(await snapshot(), archived);

    await page.setViewportSize({width: 390, height: 720});
    await page.goto(peerUrl);
    await expect(send).toBeEnabled();
    await fixture('stop');
    await expect(page.locator('#composer-notices')).toContainText('Disconnected');
    await expect(send).toBeDisabled();
    const ircOffline = await snapshot();
    await submit('/help WHOIS');
    await expect(entry('whois')).toContainText('Channel conversations only.');
    await close();
    await submit('/help notice');
    await expect(entry('notice')).toContainText('Requires a ready IRC connection and live web session.');
    await close();
    assert.deepEqual(await snapshot(), ircOffline);

    await page.evaluate(() => {
      window.socketProbe.outage = true;
      window.socketProbe.connections.at(-1).close();
    });
    await expect(page.locator('#send-availability')).toContainText('Live updates are unavailable');
    const webOffline = await snapshot({reconnecting: true});
    await submit('/help', 'button');
    await expect(entry('me')).toContainText('Requires a ready IRC connection and live web session.');
    await expect(entry('help')).toContainText('Available here.');
    await close();
    await expect(draft).toBeFocused();
    await submit('/help names extra', 'button');
    await expect(feedback).toContainText('one command name');
    await expect(draft).toHaveValue('/help names extra');
    await submit('/names');
    await expect(feedback).toContainText('Members are available in channel conversations.');
    assert.deepEqual(await snapshot({reconnecting: true}), webOffline);
    await draft.fill('Draft waiting for sign-in');
    await openDetails(page);
    await referenceButton.focus();
    await page.keyboard.press('Enter');
    await expect(help).toBeVisible();
    const beforeExpiry = await savedDraft(page);
    const beforeExpiryEffects = await snapshot({reconnecting: true});
    const signIn = page.getByRole('link', {name: 'Sign in again'});
    await expect(signIn).toBeHidden();
    await page.evaluate(() => window.SudaLive.expire());
    await expect(help).toBeHidden();
    await expect(signIn).toBeFocused();
    await expect(signIn).toHaveAttribute('href', '/login');
    await expect(referenceButton).toBeHidden();
    await expect(page.locator('#workspace-details')).not.toHaveAttribute('open', '');
    await expect(send).toBeDisabled();
    await expect(draft).toHaveValue(beforeExpiry.draft);
    assert.deepEqual(await savedDraft(page), beforeExpiry);
    assert.deepEqual(await snapshot({reconnecting: true}), beforeExpiryEffects);
    assert.deepEqual(errors, []);
  } finally { await browser.close(); }
}

run().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => lines.close());
