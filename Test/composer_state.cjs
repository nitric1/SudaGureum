const assert = require('node:assert/strict');
const readline = require('node:readline');
const fs = require('node:fs'), path = require('node:path');
const {chromium} = require('playwright');
const {expect: baseExpect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');
const expect = baseExpect.configure({timeout: 15000});
const input = readline.createInterface({input: process.stdin})[Symbol.asyncIterator]();
async function fixture(command, ...args) {
  process.stdout.write(JSON.stringify([command, ...args]) + '\n');
  const answer = await input.next(); assert.ok(!answer.done, 'IRC fixture stopped'); return JSON.parse(answer.value);
}
(async () => {
  const browser = await chromium.launch({channel: process.argv[2] || 'chrome'});
  try {
    const page = await browser.newPage({ignoreHTTPSErrors: true, viewport: {width: 1280, height: 800}});
    await watchSocket(page);
    const errors = []; page.on('pageerror', error => errors.push(error.message));
    await page.goto('https://localhost:44444/history');
    await page.getByLabel('User ID').fill(process.env.SUDA_TEST_USER);
    await page.getByLabel('Password', {exact: true}).fill(process.env.SUDA_TEST_PASSWORD);
    await page.getByRole('button', {name: 'Sign in', exact: true}).click();
    const composer = page.locator('#composer'), notices = page.locator('#composer-notices');
    const send = page.locator('#send'), draft = page.locator('#draft');
    const aboveDraft = async selector => {
      const status = page.locator(selector);
      await expect(status).toBeVisible();
      const feedback = await status.boundingBox(), input = await draft.boundingBox();
      assert.ok(feedback.y + feedback.height <= input.y + 1, selector + ' must be above the text input');
    };
    const warningGeometry = [];
    const warningPlacement = async label => {
      for (const width of [1280, 390]) {
        await page.setViewportSize({width, height: 800});
        await expect.poll(() => notices.evaluate(node => node.nextElementSibling?.id),
          {message: label + ': warnings must immediately precede the composer'}).toBe('composer');
        const result = await page.evaluate(() => {
          const status = document.getElementById('members-status'), notices = document.getElementById('composer-notices');
          const form = document.getElementById('composer'), input = form.querySelector('.compose-line');
          const rect = node => {const r=node.getBoundingClientRect();return {top:r.top,bottom:r.bottom,height:r.height};};
          return {status:rect(status),notices:rect(notices),form:rect(form),input:rect(input),
            statusNext:status.nextElementSibling?.id,noticeNext:notices.nextElementSibling?.id,
            statusCount:document.querySelectorAll('#members-status').length,
            headerHeight:document.querySelector('.workspace-header').getBoundingClientRect().height,
            logHeight:document.getElementById('history-log').getBoundingClientRect().height};
        });
        assert.equal(result.statusNext,'composer-notices',JSON.stringify(result));
        assert.equal(result.noticeNext,'composer');assert.equal(result.statusCount,1);
        assert.ok(result.status.height>0&&result.notices.height>0&&result.status.bottom<=result.notices.top+1,JSON.stringify(result));
        assert.ok(Math.abs(result.form.top-result.notices.bottom-4)<=1,JSON.stringify(result));
        assert.ok(Math.abs(result.input.top-result.form.top)<=1&&result.logHeight>40,JSON.stringify(result));
        if(width<=760)assert.equal(result.headerHeight,40);
        warningGeometry.push({label,width,...result});
        if(process.env.SUDA_TEST_ARTIFACTS) {
          fs.mkdirSync(process.env.SUDA_TEST_ARTIFACTS,{recursive:true});
          await page.screenshot({path:path.join(process.env.SUDA_TEST_ARTIFACTS,label+'-'+width+'.png')});
          fs.writeFileSync(path.join(process.env.SUDA_TEST_ARTIFACTS,'warning-geometry.json'),JSON.stringify(warningGeometry,null,2));
        }
      }
      await page.setViewportSize({width:1280,height:800});
    };

    await expect(send).toBeEnabled();
    const server = await composer.getAttribute('data-server');
    const conversation = await composer.locator('[name=conversation]').inputValue();
    await readySocket(page, 'account.open'); await readySocket(page);
    await expect.poll(() => page.evaluate(() => window.SudaRoster?.current)).toBe(true);
    await expect(notices).toBeHidden(); assert.equal(await notices.evaluate(node => node.getBoundingClientRect().height), 0);
    await expect(page.locator('#send-availability')).toBeHidden();
    await expect(page.locator('#live-status')).toHaveClass('visually-hidden');
    await expect(page.locator('#composer .command-help')).toHaveCount(0);
    await expect(page.locator('#workspace-details .command-help')).toHaveCount(1);
    assert.deepEqual(await composer.evaluate(form => {
      const ids = ['send-availability', 'channel-feedback', 'send-status', 'pending-destination',
        'recover-attempt', 'check-submission'];
      return ids.filter(id => !(document.getElementById(id).compareDocumentPosition(form) & Node.DOCUMENT_POSITION_FOLLOWING));
    }), []);
    const idleHeight = await page.locator('.workspace-composer').evaluate(node => node.getBoundingClientRect().height);
    const inputHeight = await page.locator('.compose-line').evaluate(node => node.getBoundingClientRect().height);
    assert.ok(idleHeight <= inputHeight + 16, 'Healthy idle composer should occupy one row');
    await draft.fill('draft preserved across web-only outage');
    const before = await fixture('checkpoint');
    await page.evaluate(() => { window.socketProbe.outage = true; window.socketProbe.connections.at(-1).close(); });
    await expect(send).toBeDisabled(); await expect(draft).toBeEditable();
    await expect(notices).toBeHidden(); await expect(page.locator('#live-status')).toContainText(/Live updates paused|Connecting to live/);
    await aboveDraft('#live-status');
    await aboveDraft('#send-availability');
    await draft.fill('newer edit during web-only outage');
    assert.deepEqual(await fixture('checkpoint'), before, 'WSS outage changed IRC or dispatched text');
    await page.evaluate(() => { window.socketProbe.outage = false; window.dispatchEvent(new Event('online')); });
    await expect(send).toBeEnabled(); await expect(notices).toBeHidden();
    await expect(draft).toHaveValue('newer edit during web-only outage');
    assert.deepEqual(await fixture('checkpoint'), before, 'Reconnect replayed a send');
    // Keep WSS live but delay genuine conversation frames through a native IRC reconnect.
    const joinBeforeIrc = await page.evaluate(() => window.SudaChannelControls.binding.join);
    const socketsBeforeIrc = await page.evaluate(() => window.socketProbe.connections.length);
    const opensBeforeIrc = await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'conversation.open').length);
    const priorGeneration = await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'conversation.open').at(-1).params.generation);
    const mutationCount = () => page.evaluate(() => window.socketProbe.requests.filter(request => ['submission.send', 'submission.action', 'irc.nick', 'irc.away', 'peer.ensure', 'channel.invite', 'channel.topic'].includes(request.op)).length);
    const mutationsBeforeIrc = await mutationCount();
    await page.evaluate(() => {
      const socket = window.socketProbe.connections.at(-1), deliver = socket.onmessage;
      window.heldConversations = [];
      socket.onmessage = event => {
        const frame = JSON.parse(event.data), operation = window.socketProbe.requests.find(request => request.id === frame.id)?.op;
        if (frame.event === 'conversation.batch' || operation === 'conversation.open') { window.heldConversations.push(event); return; }
        deliver.call(socket, event);
      };
      window.releaseConversations = () => {
        socket.onmessage = deliver;
        for (const event of window.heldConversations.splice(0)) deliver.call(socket, event);
      };
    });
    await fixture('cycle-irc');
    await expect(notices).toContainText(/Disconnected from|Connecting to/);
    await expect(send).toBeDisabled();
    await fixture('release-registration');
    await page.waitForFunction(server => window.socketProbe.latest['account.batch']?.data.state.servers.some(item => item.key === server && item.connection.state === 'connected'), server);
    await expect(send).toBeDisabled();
    for (const text of ['stale cached readiness', '/invite Peer', '/nick Other']) {
      await draft.fill(text); await expect(send).toBeDisabled();
      await composer.evaluate(form => form.requestSubmit());
    }
    await expect(page.locator('#topic-edit')).toBeDisabled();
    assert.equal(await mutationCount(), mutationsBeforeIrc, 'Stale message or privileged command was dispatched');
    assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'conversation.open').length), opensBeforeIrc + 1, 'IRC loss should renew one conversation generation without churn');
    assert.notEqual(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'conversation.open').at(-1).params.generation), priorGeneration);
    await expect(draft).toBeEditable();
    assert.equal(await page.evaluate(() => window.socketProbe.connections.length), socketsBeforeIrc, 'IRC recovery opened another WSS connection');
    await page.evaluate(() => window.releaseConversations());
    await expect(send).toBeEnabled();
    assert.notEqual(await page.evaluate(() => window.SudaChannelControls.binding.join), joinBeforeIrc, 'A confirmed reconnect reused the retired opaque JOIN token');
    await draft.fill('newer edit during web-only outage');
    console.error('PASS: actual same-WSS IRC recovery retires stale message/control authorization, renews one generation and opens only after genuine fresh conversation delivery');
    // Reverse the delivery order: genuine fresh conversation first, connected account last.
    const joinBeforeReverse = await page.evaluate(() => window.SudaChannelControls.binding.join);
    const opensBeforeReverse = await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'conversation.open').length);
    await page.evaluate(server => {
      const socket = window.socketProbe.connections.at(-1), deliver = socket.onmessage;
      window.heldConnected = [];
      socket.onmessage = event => {
        const frame = JSON.parse(event.data);
        if (frame.event === 'account.batch' && frame.data.state.servers.some(item => item.key === server && item.connection.state === 'connected')) {
          window.heldConnected.push(event); return;
        }
        deliver.call(socket, event);
      };
      window.releaseConnected = () => { socket.onmessage = deliver; for (const event of window.heldConnected.splice(0)) deliver.call(socket, event); };
    }, server);
    await fixture('cycle-irc');
    await expect(notices).toContainText(/Disconnected from|Connecting to/);
    await fixture('release-registration');
    await page.waitForFunction(() => {
      const probe = window.socketProbe, generation = probe.requests.filter(request => request.op === 'conversation.open').at(-1).params.generation;
      return window.heldConnected.length && ['conversation.open', 'conversation.batch'].some(name => probe.latest[name]?.data.generation === generation && probe.latest[name].data.state.send.available);
    });
    await expect(send).toBeDisabled();
    await draft.fill('/invite Peer'); await expect(send).toBeDisabled(); await composer.evaluate(form => form.requestSubmit());
    assert.equal(await mutationCount(), mutationsBeforeIrc);
    await page.evaluate(() => window.releaseConnected());
    await expect(send).toBeEnabled();
    assert.notEqual(await page.evaluate(() => window.SudaChannelControls.binding.join), joinBeforeReverse, 'Conversation-first recovery did not replace the retired JOIN token');
    assert.equal(await page.evaluate(() => window.socketProbe.requests.filter(request => request.op === 'conversation.open').length), opensBeforeReverse + 1, 'Fresh-before-connected order caused another conversation reopen');
    assert.equal(await page.evaluate(() => window.socketProbe.connections.length), socketsBeforeIrc);
    await draft.fill('newer edit during web-only outage');
    console.error('PASS: genuine fresh-conversation-before-connected order recovers without lock or extra WSS/generation churn');
    await fixture('part', conversation);
    await expect(notices).toContainText('You left #send. Rejoin to send messages.'); await expect(send).toBeDisabled();
    await draft.fill('/nick NewNick'); await expect(send).toBeEnabled();
    await draft.fill('/query Peer'); await expect(send).toBeEnabled();
    await draft.fill('/me waiting'); await expect(send).toBeDisabled();
    await fixture('server', server, 'stop');
    await expect(notices).toContainText('Disconnected from '); await expect(notices).toContainText('Connection state: stopped.');
    await expect(notices).toContainText('You left #send. Rejoin to send messages.');
    await warningPlacement('disconnected-left');
    await fixture('server', server, 'connect');
    await expect(notices).toContainText('Connecting to '); await expect(notices).toContainText('You left #send. Rejoin to send messages.');
    await warningPlacement('connecting-left');
    await expect(send).toBeDisabled(); await expect(draft).toHaveValue('/me waiting');
    await fixture('release-registration');
    await expect(notices).not.toContainText('Connecting to '); await expect(notices).toContainText('You left #send.');
    await notices.getByRole('button', {name: 'Rejoin channel', exact: true}).click();
    await expect(page.locator('#workspace-details')).toHaveAttribute('open', '');
    const key = page.locator('#rejoin-channel input[name=key]'); await expect(key).toBeFocused();
    await key.fill('fixture-key'); await page.locator('#rejoin-channel button').click();
    await expect(send).toBeEnabled(); await expect(draft).toHaveValue('/me waiting'); await expect(notices).toBeHidden();
    await page.reload(); await expect(send).toBeEnabled(); await expect(draft).toHaveValue('/me waiting');
    const refused = await fixture('join-refused');
    await page.goto('https://localhost:44444/history?conversation=' + refused);
    await expect(notices).toContainText('Join refused'); await expect(notices).toContainText('The channel key is missing or incorrect.');
    await expect(send).toBeDisabled(); await expect(draft).toBeEditable();
    await expect(notices.getByRole('link', {name: 'Review channel join'})).toHaveAttribute('href', '/channels#retry-join-' + refused);
    // Peer conversations have no join token, but must retire old send readiness too.
    await draft.fill('/query RecoveryPeer'); await expect(send).toBeEnabled(); await send.click();
    await expect(composer).toHaveAttribute('data-kind', 'peer'); await expect(send).toBeEnabled();
    for (const order of ['account-first', 'conversation-first']) {
      const before = await page.evaluate(() => ({sockets: window.socketProbe.connections.length, opens: window.socketProbe.requests.filter(request => request.op === 'conversation.open').length}));
      const mutations = await mutationCount();
      await page.evaluate(({server, order}) => {
        const socket = window.socketProbe.connections.at(-1), deliver = socket.onmessage; window.heldRecovery = [];
        socket.onmessage = event => {
          const frame = JSON.parse(event.data), operation = window.socketProbe.requests.find(request => request.id === frame.id)?.op;
          const hold = order === 'account-first' ? frame.event === 'conversation.batch' || operation === 'conversation.open' :
            frame.event === 'account.batch' && frame.data.state.servers.some(item => item.key === server && item.connection.state === 'connected');
          if (hold) { window.heldRecovery.push(event); return; } deliver.call(socket, event);
        };
        window.releaseRecovery = () => { socket.onmessage = deliver; for (const event of window.heldRecovery.splice(0)) deliver.call(socket, event); };
      }, {server, order});
      await fixture('cycle-irc'); await expect(notices).toContainText(/Disconnected from|Connecting to/);
      await fixture('release-registration');
      await page.waitForFunction(({server, order}) => {
        const probe = window.socketProbe;
        if (order === 'account-first') return probe.latest['account.batch']?.data.state.servers.some(item => item.key === server && item.connection.state === 'connected');
        const generation = probe.requests.filter(request => request.op === 'conversation.open').at(-1).params.generation;
        return window.heldRecovery.length && ['conversation.open', 'conversation.batch'].some(name => probe.latest[name]?.data.generation === generation && probe.latest[name].data.state.send.available);
      }, {server, order});
      for (const text of ['stale private message', '/nick Other', '/msg Other private']) {
        await draft.fill(text); await expect(send).toBeDisabled(); await composer.evaluate(form => form.requestSubmit());
      }
      assert.equal(await mutationCount(), mutations, 'Peer recovery dispatched stale text/command');
      await page.evaluate(() => window.releaseRecovery()); await expect(send).toBeEnabled();
      assert.deepEqual(await page.evaluate(() => ({sockets: window.socketProbe.connections.length, opens: window.socketProbe.requests.filter(request => request.op === 'conversation.open').length})), {sockets: before.sockets, opens: before.opens + 1});
      console.error('PASS: native peer same-WSS recovery ' + order + ', blocked stale dispatch and fresh reopening without replay/churn');
    }
    for (const width of [1280, 390]) {
      await page.setViewportSize({width, height: 800});
      await draft.fill('/unrecognized');
      await send.click();
      await expect(page.locator('#send-status')).toContainText('Unknown command');
      await aboveDraft('#send-status');
      await expect(draft).toHaveValue('/unrecognized');
    }
    assert.ok(!errors.length, errors.join('\n'));
    assert.equal(await page.evaluate(() => window.socketProbe.requests.some(request => /typing/i.test(request.op))), false);
  } finally { await browser.close(); }
})().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => process.exit());
