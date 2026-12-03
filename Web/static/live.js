'use strict';
(() => {
  if (window.SudaLive) return;
  const subscriptions = new Map(), requests = new Map();
  const compare = (a, b) => a.length - b.length || a.localeCompare(b);
  let socket = null, timer = null, serial = 0, failures = 0, stopped = false, expired = false;
  let epoch = null, accountSnapshot = null, unreadRevision = '0', probe = null, connectionVersion = 0;
  const emit = (name, detail) => document.dispatchEvent(new CustomEvent('sudagureum:' + name, {detail}));
  const status = text => emit('transport', text);
  const cancelRequests = () => {
    for (const request of requests.values()) if (typeof request !== 'string') request.reject(new Error('Live connection interrupted.'));
    requests.clear();
  };
  const stop = () => {
    stopped = true; accountSnapshot = null; ++connectionVersion; clearTimeout(timer); cancelRequests(); if (probe) probe.abort();
    const old = socket; socket = null; if (old) old.close(1000);
  };
  const failSession = () => { expired = true; stop(); status('Session expired. Sign in again to continue.'); };
  const deliver = (kind, data) => {
    const selected = subscriptions.get(kind);
    if (!selected || data.generation !== selected.generation) return;
    if (kind === 'account') {
      if (selected.epoch === data.epoch && compare(data.revision, selected.revision || '0') <= 0) return;
      if (epoch !== data.epoch) { epoch = data.epoch; unreadRevision = '0'; }
      selected.apply(data);
      accountSnapshot = data;
      emit('account', data);
      selected.epoch = data.epoch; selected.revision = data.revision;
    } else {
      // Reject an older complete delivery even when a fixture or proxy delays its application.
      const previous = selected.position;
      if (data.position.history_view !== selected.params.history_view) return;
      if (data.mode === 'live' && previous?.epoch === data.position.epoch && ['message', 'submission', 'gap', 'send'].some(
          key => compare(data.position[key], previous[key]) < 0)) return;
      selected.apply(data);
      selected.position = data.position;
      emit('conversation', data);
    }
  };
  const open = (kind, selected) => {
    selected.generation = kind + '-' + crypto.randomUUID(); selected.revision = '0'; selected.epoch = null;
    const id = String(++serial), params = {...selected.params, generation: selected.generation};
    if (kind === 'conversation' && selected.position) params.position = selected.position;
    if (kind === 'conversation') emit('conversation-scope', params);
    else if (kind === 'account') accountSnapshot = null;
    requests.set(id, kind); socket.send(JSON.stringify({type: 'request', id, op: kind + '.open', params}));
  };
  const reconnect = () => {
    if (stopped || socket || !subscriptions.size) return;
    status(failures ? 'Live updates paused. Reconnecting…' : 'Connecting to live history…');
    const version = ++connectionVersion;
    const current = new WebSocket('wss://' + window.location.host + '/ws'); socket = current;
    current.onopen = () => {
      if (socket !== current || stopped) return;
      failures = 0; cancelRequests();
      for (const [kind, selected] of subscriptions) open(kind, selected);
      emit('connected', null);
    };
    current.onmessage = event => {
      if (socket !== current || stopped) return;
      try {
        const envelope = JSON.parse(event.data);
        if (envelope.type === 'event') {
          if (envelope.event === 'account.batch') deliver('account', envelope.data);
          else if (envelope.event === 'conversation.batch') deliver('conversation', envelope.data);
          else if (envelope.event === 'members.changed') emit('members-changed', envelope.data);
        } else {
          const kind = requests.get(envelope.id); if (!kind) return;
          requests.delete(envelope.id);
          if (typeof kind !== 'string') {
            if (envelope.type === 'error') {
              const code = envelope.error.code;
              const messages = {invalid_content: 'Enter one nonempty line within the IRC byte limit, without protocol or CTCP delimiters.',
                submission_conflict: 'This submission ID already belongs to different text.',
                submission_not_found: 'Submission not found.', conversation_not_found: 'Conversation not found.',
                invalid_request: 'The request was rejected.', unavailable: 'The saved result is temporarily unavailable.'};
              const error = new Error(messages[code] || code); error.code = code; kind.reject(error);
            } else kind.resolve(envelope.data);
            return;
          }
          if (envelope.type === 'error') throw new Error(envelope.error.code);
          deliver(kind, envelope.data);
        }
      } catch (_) { current.close(); }
    };
    current.onclose = async () => {
      if (socket !== current || stopped) return;
      socket = null; accountSnapshot = null; cancelRequests(); status('Live updates paused. Reconnecting…');
      emit('disconnected', null);
      // Browsers hide an upgrade's HTTP status. Probe only after a failed transport, never while idle.
      const controller = new AbortController(); probe = controller;
      const deadline = setTimeout(() => controller.abort(), 15000);
      try {
        const response = await fetch('/session', {cache: 'no-store', signal: controller.signal});
        if (version !== connectionVersion || stopped) return;
        if (response.status === 401) { failSession(); return; }
      } catch (_) {} finally { clearTimeout(deadline); if (probe === controller) probe = null; }
      if (!stopped && version === connectionVersion) timer = setTimeout(reconnect, Math.min(1500 * 2 ** Math.min(failures++, 5), 30000));
    };
    current.onerror = () => {};
  };
  window.SudaLive = {
    request(op, params, onDispatched) {
      if (stopped || socket?.readyState !== WebSocket.OPEN) return Promise.reject(new Error('Live connection unavailable.'));
      return new Promise((resolve, reject) => {
        const id = String(++serial);
        const deadline = setTimeout(() => { requests.delete(id); reject(new Error('Live request timed out.')); }, 15000);
        requests.set(id, {resolve: data => { clearTimeout(deadline); resolve(data); },
          reject: error => { clearTimeout(deadline); reject(error); }});
        try { socket.send(JSON.stringify({type: 'request', id, op, params})); }
        catch (error) { requests.delete(id); clearTimeout(deadline); reject(error); return; }
        onDispatched?.();
      });
    },
    subscribe(kind, params, apply, position = null) {
      const selected = {params, apply, position}; subscriptions.set(kind, selected);
      if (socket?.readyState === WebSocket.OPEN) open(kind, selected);
      else if (!socket && !stopped) { clearTimeout(timer); timer = setTimeout(reconnect, 0); }
    },
    get epoch() { return epoch; },
    get accountSnapshot() { return accountSnapshot; },
    get unreadRevision() { return unreadRevision; },
    acceptUnread(revision) {
      if (compare(revision, unreadRevision) < 0) return false;
      unreadRevision = revision; return true;
    },
    stop, expire: failSession
  };
  window.addEventListener('pagehide', stop);
  window.addEventListener('pageshow', event => {
    if (event.persisted && !expired) { stopped = false; emit('resume', null); reconnect(); }
  });
  window.addEventListener('online', () => { if (!stopped && !socket) { clearTimeout(timer); reconnect(); } });
  document.querySelectorAll('form[action="/logout"]').forEach(form => form.addEventListener('submit', stop));
})();
(() => {
  const supported = window.isSecureContext && typeof Notification !== 'undefined' && navigator.locks && window.indexedDB && window.BroadcastChannel;
  const compare = (a, b) => a.length - b.length || a.localeCompare(b);
  const panel = document.createElement('p'), button = document.createElement('button'), status = document.createElement('span');
  panel.id = 'mention-notifications'; button.id = 'notification-toggle'; button.type = 'button'; button.disabled = true;
  button.textContent = 'Enable mention notifications'; status.id = 'notification-status'; status.setAttribute('role', 'status');
  panel.append(button, ' ', status);
  (document.getElementById('workspace-preferences') || document.getElementById('main-content') || document.body).append(panel);
  let database = null, scope = null, bus = null, initialized = false, online = false, disposed = false, running = false;
  let desired = false, latest = '0', releaseActivity = null, focusLease = null, lifecycle = 0, initialization = 0, rerun = false;
  const shown = new Set();
  const closeShown = () => { for (const notification of shown) notification.close(); shown.clear(); };
  const display = (enabled, text) => {
    desired = enabled; button.textContent = enabled ? 'Disable mention notifications' : 'Enable mention notifications';
    button.disabled = !supported || !initialized || !online;
    status.textContent = text || (enabled ? 'Mention notifications are enabled in this browser.' : 'Mention notifications are off. Unread mentions remain available.');
  };
  if (!supported) display(false, 'Browser notifications are unavailable. Use Unread mentions.');
  const state = mutate => new Promise((resolve, reject) => {
    const transaction = database.transaction('accounts', 'readwrite'), store = transaction.objectStore('accounts');
    const request = store.get(scope); let value;
    request.onsuccess = () => { value = request.result || {enabled: false, cursor: '0'}; if (mutate) { mutate(value); store.put(value, scope); } };
    transaction.oncomplete = () => resolve(value); transaction.onerror = transaction.onabort = () => reject(transaction.error || new Error('Notification storage unavailable.'));
  });
  const lockName = kind => 'SudaGureum:notifications:' + scope + ':' + kind;
  const hold = async name => {
    let release, acquired;
    const ready = new Promise(resolve => { acquired = resolve; });
    navigator.locks.request(name, {mode: 'shared'}, () => new Promise(resolve => { release = resolve; acquired(); }));
    await ready; return () => release();
  };
  const focusedName = (server, channel) => lockName('focus:' + JSON.stringify([server, channel]));
  const updateFocus = () => {
    const form = document.getElementById('composer');
    const active = initialized && !disposed && form && form.dataset.kind === 'channel' && document.visibilityState === 'visible' && document.hasFocus();
    const name = active ? focusedName(form.dataset.server, form.elements.conversation.value) : null;
    if (active && focusLease?.name === name) return;
    if (focusLease) { focusLease.release(); focusLease = null; }
    if (!active) return;
    const lease = focusLease = {name, release: () => {}, cancelled: false};
    lease.release = () => { lease.cancelled = true; };
    hold(name).then(release => {
      if (lease.cancelled) release(); else lease.release = release;
    });
  };
  const synchronize = async () => {
    if (disposed) return;
    const value = await state();
    if (value.enabled && Notification.permission !== 'granted') {
      await state(current => { current.enabled = false; }); closeShown();
      display(false, 'Notification permission is not granted. Use Unread mentions.');
    } else { if (!value.enabled) closeShown(); display(value.enabled); }
  };
  const work = async () => {
    if (!initialized || disposed || !online) return;
    if (running) { rerun = true; return; }
    running = true; rerun = false;
    const version = lifecycle;
    try {
      await navigator.locks.request(lockName('work'), async () => {
        let current = await state();
        if (!current.enabled || Notification.permission !== 'granted') { await synchronize(); return; }
        while (!disposed && online && version === lifecycle && compare(current.cursor, latest) < 0) {
          const page = await window.SudaLive.request('mentions.since', {after: current.cursor});
          for (const mention of page.entries) {
            if (disposed || !online || version !== lifecycle || Notification.permission !== 'granted') return;
            const target = new URL('/history?conversation=' + mention.conversation + '&message=' + mention.message + '#message-' + mention.message, location.origin);
            const locks = await navigator.locks.query();
            const focused = locks.held.some(lock => lock.name === focusedName(mention.server, mention.conversation));
            let claimed = false;
            current = await state(value => {
              if (value.enabled && compare(mention.message, value.cursor) > 0) { value.cursor = mention.message; claimed = true; }
            });
            // Commit the claim before invoking the native API, including suppressed messages.
            if (!claimed || focused || disposed || !online || version !== lifecycle || Notification.permission !== 'granted') continue;
            const notification = new Notification('Mention from ' + mention.sender, {body: mention.text, tag: scope + ':' + mention.message});
            shown.add(notification); notification.onclose = () => shown.delete(notification);
            notification.onclick = () => {
              notification.close();
              if (!disposed && online) { window.focus(); window.location.assign(target.href); }
            };
          }
          current = await state(value => { if (compare(page.through, value.cursor) > 0) value.cursor = page.through; });
          if (!page.more) break;
        }
      });
    } catch (_) {
      if (online && !disposed) display(desired, 'Notifications are paused. Unread mentions remain available.');
    } finally { running = false; if (rerun) work(); }
  };
  const initialize = async data => {
    const version = ++initialization;
    try {
      database = await new Promise((resolve, reject) => {
        const request = indexedDB.open('SudaGureumNotifications', 1);
        request.onupgradeneeded = () => request.result.createObjectStore('accounts');
        request.onsuccess = () => resolve(request.result); request.onerror = () => reject(request.error);
      });
      await navigator.locks.request(lockName('work'), async () => {
        if (disposed || version !== initialization) return;
        const locks = await navigator.locks.query();
        // A live tab retains this lock through WSS outages. A new group starts at its fresh snapshot.
        if (!locks.held.some(lock => lock.name === lockName('activity')))
          await state(value => { value.cursor = data.state.mention_through; });
        releaseActivity = await hold(lockName('activity'));
      });
      if (disposed || version !== initialization) { if (releaseActivity) releaseActivity(); releaseActivity = null; return; }
      bus = new BroadcastChannel(lockName('preferences'));
      bus.onmessage = () => { synchronize().then(work).catch(() => {}); };
      initialized = true; await synchronize(); updateFocus(); work();
      try {
        const permission = await navigator.permissions.query({name: 'notifications'});
        permission.onchange = () => { synchronize().then(() => bus?.postMessage('changed')).catch(() => {}); };
      } catch (_) {}
    } catch (_) { display(false, 'Notification coordination is unavailable. Use Unread mentions.'); }
  };
  button.onclick = async () => {
    if (!initialized || !online || disposed) return;
    const enable = !desired;
    // Invoke permission directly in this explicit gesture, before any asynchronous storage or locking.
    const permission = enable && Notification.permission === 'default' ? Notification.requestPermission() : Promise.resolve(Notification.permission);
    button.disabled = true;
    try {
      const granted = await permission;
      if (!enable) {
        await state(value => { value.enabled = false; }); closeShown();
        await synchronize(); bus?.postMessage('changed'); return;
      }
      await navigator.locks.request(lockName('work'), async () => {
        if (!online || disposed) return;
        const current = await state();
        if (!current.enabled && granted === 'granted') {
          const baseline = await window.SudaLive.request('mentions.since', {});
          if (!online || disposed) return;
          await state(value => { value.cursor = baseline.through; value.enabled = true; });
        }
        await synchronize(); bus?.postMessage('changed');
      });
    } catch (_) { display(false, 'Notifications could not be enabled. Use Unread mentions.'); }
    finally { if (!disposed) await synchronize(); }
  };
  document.addEventListener('sudagureum:account', event => {
    const data = event.detail;
    if (!supported || disposed) return;
    if (!scope) { scope = data.notification_scope; latest = data.state.mention_through; online = true; initialize(data); }
    else if (scope === data.notification_scope) { latest = data.state.mention_through; online = true; if (initialized) { display(desired); updateFocus(); work(); } }
  });
  const pause = () => { online = false; ++lifecycle; closeShown(); updateFocus(); display(desired); };
  const stop = () => {
    disposed = true; ++initialization; pause(); if (releaseActivity) releaseActivity(); releaseActivity = null;
    if (bus) bus.close(); bus = null;
  };
  document.addEventListener('sudagureum:disconnected', pause);
  document.addEventListener('sudagureum:transport', event => { if (event.detail.startsWith('Session expired')) stop(); });
  window.addEventListener('pagehide', stop);
  document.querySelectorAll('form[action="/logout"]').forEach(form => form.addEventListener('submit', stop));
  for (const name of ['focus', 'blur']) window.addEventListener(name, updateFocus);
  document.addEventListener('visibilitychange', updateFocus);
  document.addEventListener('sudagureum:resume', () => {
    disposed = false; initialized = false; scope = null; running = false;
  });
})();
