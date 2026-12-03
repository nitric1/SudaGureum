// Exercise the actual composer through its DOM and existing delivery events without a service.
// DOM/transport doubles are test-only; runtime acceptance remains in composer_state.py.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const {webcrypto} = require('node:crypto');
class Element {
  constructor() {this.clientTop=0;this.clientLeft=0;this.clientWidth=1000; this.scrollHeight = 600; this.scrollTop = 0; this.clientHeight = 600; this.dataset = {}; this.children = []; this.handlers = new Map(); this.value = ''; this.textContent = ''; this.hidden = false; this.disabled = false; }
  addEventListener(name, callback) { if (!this.handlers.has(name)) this.handlers.set(name, []); this.handlers.get(name).push(callback); }
  dispatchEvent(event) { for (const callback of this.handlers.get(event.type) || []) callback(event); return true; }
  async fire(type, detail) { for (const callback of this.handlers.get(type) || []) await callback({type, detail, preventDefault() {}}); }
  append(...children) { for (const child of children) child.parentElement = this; this.children.push(...children); }
  remove() { if (this.parentElement) this.parentElement.children = this.parentElement.children.filter(child => child !== this); this.parentElement = null; }
  prepend(...children) { this.children.unshift(...children); }
  closest() { return null; }
  getBoundingClientRect() { return {top: 0, bottom: 600, left: 0, right: 900}; }
  get cells() { return this.children; }
  querySelectorAll() { return []; }
  querySelector() { return null; }
  replaceChildren(...children) { this.children = children; }
  focus() { this.focused = true; }
  setAttribute() {}
}
function fixture(kind = 'channel', saved = null) {
  const ids = new Map(), add = id => { const node = new Element(); ids.set(id, node); return node; };
  for (const id of ['history-log', 'composer', 'draft', 'send', 'send-status', 'send-availability', 'composer-notices', 'channel-feedback',
    'history-messages', 'live-status', 'new-messages', 'check-submission', 'recover-attempt', 'pending-destination', 'history-attempts',
    'sign-out', 'peer-open', 'rejoin-channel']) add(id);
  const form = ids.get('composer');
  form.dataset = {account: 'owner', server: 'server-1', kind, target: kind === 'channel' ? '#room' : 'Peer', latest: '/history?conversation=9007199254740999'};
  form.elements = {conversation: {value: '9007199254740999'}};
  const table = ids.get('history-messages'); table.dataset = {earlier: 'false', cursor: '0', revision: '0'}; table.tBodies = [new Element()];
  ids.get('send').disabled = true;
  const details = new Element(), key = new Element();
  const rejoin = ids.get('rejoin-channel'); rejoin.closest = () => details; rejoin.querySelector = () => key;
  const document = new Element(); document.createElement = () => new Element(); document.getElementById = id => ids.get(id) || null;
  document.documentElement = {scrollHeight: 600}; document.body = new Element(); document.visibilityState = 'visible';
  const window = new Element(); window.innerHeight = 600; window.innerWidth = 900; window.scrollY = 0;
  window.scrollTo = window.scrollBy = () => {}; window.location = {hash: '', assign() {}};
  const storage = new Map(), storageKey = 'SudaGureumDraft:0.9:' + JSON.stringify(['owner', 'server-1', kind, form.elements.conversation.value]);
  if (saved) storage.set(storageKey, JSON.stringify(saved));
  const requests = [];
  let apply, subscriptions = 0, currentGeneration = 'view-1';
  window.SudaLive = {subscribe(name, params, callback) {
    apply = callback;
    if (++subscriptions > 1) {
      currentGeneration = 'view-' + subscriptions;
      document.dispatchEvent(new CustomEvent('sudagureum:conversation-scope', {detail: {...params, generation: currentGeneration}}));
    }
  }, request(op, params) {
    requests.push({op, params});
    return Promise.resolve({...params, state: 'unknown', text: 'held text', detail: 'Fixture unknown outcome'});
  }};
  vm.runInNewContext(fs.readFileSync(path.join(__dirname, '../Web/static/history.js'), 'utf8'), {
    window, document, console, CustomEvent, TextEncoder, URLSearchParams, crypto: webcrypto,
    sessionStorage: {getItem: key => storage.get(key) || null, setItem: (key, value) => storage.set(key, value)},
    setTimeout() { return 1; }, clearTimeout() {}, requestAnimationFrame() { return 1; }, cancelAnimationFrame() {},
    getComputedStyle: () => ({overflowX: 'visible', overflowY: 'visible'}), ResizeObserver: class {observe() {}}
  });
  const event = (name, detail) => document.fire('sudagureum:' + name, detail);
  const account = (state = 'connected', diagnostic = '', epoch = 'epoch-1', key = 'server-1') => event('account', {
    epoch, state: {servers: [{key, label: 'Network [one]', connection: {state, diagnostic}}]}
  });
  const scope = (generation = currentGeneration) => { currentGeneration = generation; return event('conversation-scope', {server: form.dataset.server, conversation: form.elements.conversation.value, generation}); };
  const delivery = (membership = 'joined', available = true, generation = currentGeneration, epoch = 'epoch-1', controls = true) => apply({
    server: form.dataset.server, conversation: form.elements.conversation.value, kind, generation,
    history: 'continued', more: false, entries: [], position: {epoch, message: '0'},
    state: {membership: {state: membership, reason: membership === 'refused' ? 'Bad key <private>' : ''},
      topic: {text: null}, send: {available, feedback: 'Specific send feedback'}, controls: {available: controls, join: 'join-' + generation},
      submissions: {changes: []}}
  });
  const draft = async text => { ids.get('draft').value = text; await ids.get('draft').fire('input'); };
  return {ids, details, key, account, scope, delivery, event, draft, requests, storage, storageKey,
    warning: () => ids.get('composer-notices').children[0].textContent, window};
}
(async () => {
  const f = fixture();
  await f.draft('kept draft'); await f.scope(); f.delivery();
  assert.equal(f.ids.get('send').disabled, true, 'Conversation availability cannot replace account readiness');
  await f.account(); assert.equal(f.ids.get('send').disabled, false); assert.equal(f.ids.get('composer-notices').hidden, true);
  assert.equal(f.ids.get('send-availability').hidden, true, 'Healthy composer has no readiness notice');
  assert.equal(f.ids.get('live-status').className, 'visually-hidden', 'Idle synchronization status has no visual row');
  await f.event('transport', 'Live updates paused. Reconnecting…');
  assert.equal(f.ids.get('live-status').className, '', 'Meaningful web connection feedback stays visible');
  f.delivery('joined', false);
  assert.equal(f.warning(), '', 'Unavailable sending is not departure or disconnection');
  for (const command of ['/nick Other', '/away gone', '/query Peer', '/msg Peer hello', '/topic']) {
    await f.draft(command); assert.equal(f.ids.get('send').disabled, false, command);
  }
  for (const command of ['/topic edited', '/invite Peer', '/mode +o Peer', '/kick Peer']) {
    await f.draft(command); assert.equal(f.ids.get('send').disabled, false, command);
    f.delivery('joined', false, undefined, 'epoch-1', false); assert.equal(f.ids.get('send').disabled, true, command + ' needs channel controls');
    f.delivery('joined', false);
  }
  for (const text of ['ordinary', '/me action', '//literal']) { await f.draft(text); assert.equal(f.ids.get('send').disabled, true); }
  await f.account('connecting', 'Registration pending'); f.delivery('archived', false);
  assert.match(f.warning(), /Connecting to Network \[one\]\. Connection state: connecting\. Registration pending You left #room\./);
  assert.equal(f.ids.get('draft').disabled, false);
  await f.ids.get('composer-notices').children[2].fire('click'); assert.equal(f.details.open, true); assert.equal(f.key.focused, true);
  for (const state of ['stopped', 'waiting_to_retry', 'needs_attention']) {
    await f.account(state, 'Specific <diagnostic>'); f.delivery('archived', true);
    assert.match(f.warning(), /Disconnected from Network \[one\]\./); assert.ok(f.warning().includes(state));
    assert.ok(f.warning().includes('Specific <diagnostic>')); assert.ok(f.warning().includes('You left #room.'));
    assert.equal(f.ids.get('send').disabled, true);
    const before = f.requests.length; await f.ids.get('composer').fire('submit'); assert.equal(f.requests.length, before, 'Form dispatch is gated too');
  }
  await f.account();
  for (const state of ['joining', 'refused', 'leaving', 'stopped']) {
    f.delivery(state, false); assert.doesNotMatch(f.warning(), /You left|Disconnected/);
    if (state === 'refused') assert.ok(f.warning().includes('Bad key <private>'));
  }
  f.delivery(); await f.draft('web-only draft'); await f.event('disconnected');
  assert.equal(f.ids.get('send').disabled, true); assert.equal(f.warning(), ''); assert.equal(f.ids.get('draft').value, 'web-only draft');
  assert.match(f.ids.get('send-availability').textContent, /Live updates/);
  await f.scope('view-2'); f.delivery('joined', true, 'view-1'); await f.account();
  assert.equal(f.ids.get('send').disabled, true, 'Stale conversation generation cannot restore readiness');
  f.delivery('joined', true, 'view-2'); assert.equal(f.ids.get('send').disabled, false);
  assert.equal(f.requests.filter(r => r.op === 'submission.send').length, 0, 'Reconnect never replays a send');
  await f.account('connected', '', 'new-epoch'); assert.equal(f.ids.get('send').disabled, true);
  f.delivery('joined', true, 'view-2', 'new-epoch'); assert.equal(f.ids.get('send').disabled, false);
  await f.account('connected', '', 'new-epoch', 'other-server'); assert.equal(f.ids.get('send').disabled, true);
  assert.equal(f.warning(), '', 'Another server cannot establish current IRC state');
  await f.event('transport', 'Session expired. Sign in again to continue.'); await f.account();
  assert.equal(f.ids.get('send').disabled, true); assert.equal(f.ids.get('draft').value, 'web-only draft');
  const peer = fixture('peer'); await peer.scope(); await peer.account(); peer.delivery('archived');
  assert.equal(peer.warning(), '', 'Peer has no membership'); assert.equal(peer.ids.get('send').disabled, false);
  await peer.draft('/topic'); assert.equal(peer.ids.get('send').disabled, true);
  const pending = fixture('channel', {draft: 'newer edit', revision: 2, pending: {id: 'pending-id', text: 'held text', revision: 1, server: 'server-1', conversation: '9007199254740999'}});
  await pending.scope(); await pending.account(); pending.delivery();
  assert.equal(pending.ids.get('send').disabled, true, 'Pending result preserves duplicate-send gate');
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(pending.ids.get('draft').value, 'newer edit');
  assert.ok(pending.requests.every(r => r.op === 'submission.get'), 'Recovery only looks up saved results');
  const attempt = {id: 'held-chat', text: 'recoverable chat', revision: 1,
    server: 'server-1', conversation: '9007199254740999', operation: 'submission.send'};
  const local = fixture('channel', {draft: '', revision: 1, pending: attempt, lastAttempt: {id: 'previous-attempt'}});
  const submit = () => local.ids.get('composer').fire('submit');
  const stored = () => JSON.parse(local.storage.get(local.storageKey));
  let reveals = 0;
  local.window.SudaRevealMembers = opener => { assert.equal(opener, local.ids.get('draft')); ++reveals; };
  for (const state of ['IRC unavailable', 'WSS disconnected']) {
    if (state === 'IRC unavailable') await local.account('stopped');
    else await local.event('disconnected');
    for (const text of ['ordinary chat', '//names']) {
      await local.draft(text); assert.equal(local.ids.get('send').disabled, true);
      await submit(); assert.equal(stored().draft, text);
    }
    await local.draft('/NaMeS ');
    assert.equal(local.ids.get('send').disabled, false, state);
    await submit();
    assert.equal(stored().draft, '');
    assert.deepEqual(stored().pending, attempt);
    assert.deepEqual(stored().lastAttempt, {id: 'previous-attempt'});
  }
  assert.equal(reveals, 2);
  await local.draft('/names Extra'); await submit();
  assert.equal(stored().draft, '/names Extra');
  assert.match(local.ids.get('send-status').textContent, /without arguments/);
  assert.equal(reveals, 2);
  local.window.SudaRevealMembers = () => { void local.draft('newer edit while focusing the roster'); };
  await local.draft('/names'); await submit();
  assert.equal(stored().draft, 'newer edit while focusing the roster');
  assert.deepEqual(stored().pending, attempt);
  assert.deepEqual(local.requests, []);
  await local.event('transport', 'Session expired. Sign in again to continue.');
  await local.draft('/names');
  assert.equal(local.ids.get('send').disabled, true);
  await submit();
  assert.equal(stored().draft, '/names');
  assert.deepEqual(stored().pending, attempt);
  assert.equal(reveals, 2);
  assert.deepEqual(local.requests, []);

  await peer.event('disconnected'); await peer.draft('/names');
  assert.equal(peer.ids.get('send').disabled, false);
  await peer.ids.get('composer').fire('submit');
  assert.match(peer.ids.get('send-status').textContent, /available in channel conversations/);
  assert.equal(peer.ids.get('draft').value, '/names');
  assert.deepEqual(peer.requests, []);
  const notice = fixture('channel');
  await notice.scope(); await notice.account(); notice.delivery('archived', false);
  await notice.draft('/NoTiCe Alice one');
  assert.equal(notice.ids.get('send').disabled, false, 'NOTICE uses IRC readiness independent of the source channel');
  const noticeForm = notice.ids.get('composer'), noticeStatus = notice.ids.get('send-status');
  let finish;
  notice.window.SudaLive.request = (op, params, dispatched) => {
    notice.requests.push({op, params: JSON.parse(JSON.stringify(params))});
    dispatched();
    return new Promise(resolve => { finish = resolve; });
  };
  const pendingNotice = noticeForm.fire('submit');
  assert.equal(notice.ids.get('send').disabled, true, 'Only one composer NOTICE can be in flight');
  await notice.draft('newer edit');
  finish({state: 'written', history_saved: true, destination: '201', message: '501'});
  await pendingNotice;
  assert.equal(notice.ids.get('draft').value, 'newer edit');
  assert.equal(noticeStatus.children.at(-1).href, '/history?conversation=201&message=501');
  assert.deepEqual(notice.requests, [{op: 'irc.notice', params: {server: 'server-1', conversation: '9007199254740999',
    generation: 'view-1', target: 'Alice', text: 'one'}}]);
  await notice.draft('/notice Alice two');
  const unknownNotice = noticeForm.fire('submit');
  finish({state: 'unconfirmed', history_saved: false, destination: null, message: null});
  await unknownNotice;
  assert.match(noticeStatus.textContent, /outcome unconfirmed/);
  assert.equal(notice.ids.get('draft').value, '/notice Alice two');
  assert.equal(JSON.parse(notice.storage.get(notice.storageKey)).pending, null);
  await notice.event('disconnected');
  await noticeForm.fire('submit');
  assert.equal(notice.requests.length, 2, 'The offline composer cannot replay a notice');
  console.log('PASS: scoped NOTICE request, duplicate gate, destination link, newer drafts, and unconfirmed outcome');
  console.log('PASS: account/conversation agreement, state notices, command gates, generation/epoch retirement, WSS-only outage, draft/pending recovery, DM and rejoin focus');
})().catch(error => { console.error(error); process.exitCode = 1; });
