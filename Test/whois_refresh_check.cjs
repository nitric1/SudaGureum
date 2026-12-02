// Controlled DOM/event fixture for the actual WHOIS handler; no browser, socket or dependency.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');

class Node {
  constructor(tag = '', id = '') { this.tag = tag; this.id = id; this.children = []; this.dataset = {}; this.listeners = new Map(); this.hidden = false; this.text = ''; }
  addEventListener(name, fn) { if (!this.listeners.has(name)) this.listeners.set(name, []); this.listeners.get(name).push(fn); }
  dispatchEvent(event) { for (const fn of this.listeners.get(event.type) || []) fn(event); }
  append(...nodes) { for (const node of nodes) { this.children.push(node); node.parent = this; } }
  replaceChildren(...nodes) { this.children = []; this.text = ''; this.append(...nodes); }
  get textContent() { return this.text + this.children.map(node => node.textContent).join(''); }
  set textContent(value) { this.text = value; this.children = []; }
  contains(node) { return node === this || this.children.some(child => child.contains(node)); }
  closest(selector) { return this.className === selector.slice(1) ? this : this.parent?.closest(selector) || null; }
}
class CustomEvent { constructor(type, options = {}) { this.type = type; this.detail = options.detail; } }

async function fixture() {
  const document = new Node(), window = new Node();
  const ids = new Map(['member-whois', 'members-list', 'whois-status', 'whois-details'].map(id => [id, new Node('', id)]));
  const form = new Node(), row = new Node(), button = new Node();
  row.className = 'member-row'; row.dataset.member = 'original'; button.className = 'member-whois'; row.append(button); ids.get('members-list').append(row);
  ids.get('members-list').querySelectorAll = () => [button];
  document.getElementById = id => ids.get(id) || null;
  document.querySelectorAll = selector => selector === 'form[action="/logout"]' ? [form] : [];
  document.createElement = tag => new Node(tag);
  document.createDocumentFragment = () => new Node('fragment');
  const requests = [], timers = new Map(); let now = 0, timerSerial = 0;
  window.SudaRoster = {current: true, snapshot: {server: 'server', channel: '2', generation: 'view', membership: '11',
    mapping_generation: '0', availability_generation: '4', state: 'ready', members: [{nickname: 'Peer', member: 'original'}]}};
  window.SudaChannelControls = {binding: {server:'server',channel:'2',generation:'view',join:'current-join'}};
  window.SudaLive = {request: (op, params) => new Promise((resolve, reject) => requests.push({op, params, resolve, reject}))};
  for (const name of ['localStorage', 'sessionStorage', 'indexedDB'])
    Object.defineProperty(window, name, {get() { throw new Error('Private UI touched storage'); }});
  const context = {window, document, CustomEvent,
    setTimeout: (fn, delay) => { const id = ++timerSerial; timers.set(id, {fn, at: now + delay}); return id; },
    clearTimeout: id => timers.delete(id)};
  vm.runInNewContext(fs.readFileSync(path.join(__dirname, '../Web/static/history.js'), 'utf8'), context);
  const tick = async () => { await Promise.resolve(); await Promise.resolve(); };
  const emit = name => document.dispatchEvent(new CustomEvent('sudagureum:' + name, {detail: window.SudaRoster.snapshot}));
  const click = async () => { ids.get('members-list').dispatchEvent({type: 'click', target: button}); await tick(); };
  const success = index => requests[index].resolve({...requests[index].params,
    whois: {nickname: 'Peer', username: 'private-user', hostname: 'private-host', realname: 'private-details', account: 'private-account'}});
  return {document, window, ids, form, row, requests, tick, emit, click, success,
    advance: async millis => { now += millis; for (const [id, timer] of [...timers]) if (timer.at <= now) { timers.delete(id); timer.fn(); } await tick(); }};
}

(async () => {
  const f = await fixture();
  await f.click(); assert.equal(f.requests.length, 1);
  // S4-03: an unrelated JOIN/role change marks the old complete roster provisional.
  f.window.SudaRoster.current = false; f.emit('roster-stale');
  f.success(0); await f.tick();
  assert.equal(f.ids.get('whois-details').textContent, '', 'Reply applied before refreshed token confirmation');
  assert.equal(f.ids.get('member-whois').hidden, false, 'Provisional notification discarded selection');
  f.window.SudaRoster.snapshot.members.push({nickname: 'Visitor', member: 'visitor'});
  f.window.SudaRoster.current = true; f.emit('roster');
  assert.ok(f.ids.get('whois-details').textContent.includes('private-account'), 'Confirmed same token lost pending result');
  f.window.SudaRoster.current = false; f.emit('roster-stale');
  assert.ok(f.ids.get('whois-details').textContent.includes('private-account'), 'Provisional role change cleared shown details');
  f.window.SudaRoster.snapshot.members[0].prefix = '@'; f.window.SudaRoster.current = true; f.emit('roster');
  assert.ok(f.ids.get('whois-details').textContent.includes('private-account'), 'Role-only update cleared shown details');

  await f.click(); assert.equal(f.requests.length, 2);
  f.window.SudaRoster.current = false; f.emit('roster-stale');
  f.success(1); await f.tick();
  // A confirmed replacement using the same nickname must never receive the old body.
  f.window.SudaRoster.snapshot.members[0] = {nickname: 'Peer', member: 'replacement'};
  f.row.dataset.member = 'replacement'; f.window.SudaRoster.current = true; f.emit('roster');
  assert.equal(f.ids.get('member-whois').hidden, true);
  assert.equal(f.ids.get('whois-details').textContent, '');
  await f.click(); assert.equal(f.requests[2].params.member, 'replacement');
  f.window.SudaRoster.current = false; f.emit('roster-stale'); f.success(2); await f.tick();
  await f.advance(8000);
  assert.equal(f.ids.get('whois-status').textContent, 'The lookup timed out.', 'Provisional confirmation renewed deadline');
  assert.equal(f.ids.get('whois-details').textContent, '');
  f.window.SudaRoster.current = true; f.emit('roster');
  assert.equal(f.ids.get('whois-details').textContent, '', 'Timed out deferred response resurrected');
  await f.click(); f.success(3); await f.tick();
  f.form.dispatchEvent({type: 'submit'});
  assert.equal(f.ids.get('member-whois').hidden, true);
  assert.equal(f.ids.get('whois-details').textContent, '');
  assert.equal(f.requests.length, 4, 'Roster refresh retried WHOIS');
  const g = await fixture();
  await g.click();
  g.window.SudaRoster.snapshot.members.push({nickname: 'Other', member: 'other'});
  const otherRow = new Node(), otherButton = new Node();
  otherRow.className = 'member-row'; otherRow.dataset.member = 'other';
  otherButton.className = 'member-whois'; otherRow.append(otherButton); g.ids.get('members-list').append(otherRow);
  g.window.SudaRoster.current = false; g.emit('roster-stale');
  g.ids.get('members-list').dispatchEvent({type: 'click', target: otherButton});
  g.success(0); await g.tick();
  g.window.SudaRoster.current = true; g.emit('roster');
  assert.equal(g.ids.get('whois-details').textContent, '', 'Different-row click during refresh resurrected old identity');
  assert.equal(g.requests.length, 1, 'Provisional row click issued a replacement request');
  console.log('PASS: actual WHOIS UI retains same-token provisional refresh, defers replies, rejects replacement, preserves timeout and clears logout without storage');
})().catch(error => { console.error(error); process.exitCode = 1; });
