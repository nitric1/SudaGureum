'use strict';
(() => {
  const unreadOnly = !!document.getElementById('unread-list');
  const list = document.getElementById(unreadOnly ? 'unread-list' : 'channel-list');
  const peers = document.getElementById('peer-list');
  const peerRows = new Map(Array.from(peers?.children || [], row => [row.dataset.conversationId, row]));
  const serverList = document.getElementById('server-list'), mentions = document.getElementById('mention-list');
  if (!list && !peers && !serverList && !mentions) return;
  const scope = (list || peers || serverList || mentions).dataset.unreadScope;
  const compare = (a, b) => a.length - b.length || a.localeCompare(b);
  const node = (tag, text) => { const value = document.createElement(tag); if (text !== undefined) value.textContent = text; return value; };
  const rows = new Map(Array.from(list?.children || [], row => [row.dataset.channelId, row]));
  const csrf = document.querySelector('input[name="csrf"]')?.value;
  const history = document.getElementById('history-messages');
  const joins = document.getElementById('server-joins');
  const catalog = document.getElementById('workspace-catalog');
  const groups = new Map();
  const joinItems = new Map(Array.from(joins?.children || [], item => [item.dataset.serverJoin, item]));
  const selectedConversation = document.getElementById('composer')?.elements.conversation.value;
  const arrange = (parent, order) => {
    for (const [index, item] of order.entries())
      if (parent.children[index] !== item) parent.insertBefore(item, parent.children[index] || null);
  };
  const groupCatalog = servers => {
    if (!catalog) return;
    const present = new Set();
    for (const server of servers) {
      present.add(server.key);
      let group = groups.get(server.key);
      if (!group) {
        const section = node('section'); section.dataset.catalogServer = server.key;
        const heading = node('h3'); heading.append(label(server));
        group = {section, lists: new Map(), empty: new Map()};
        section.append(heading);
        for (const [kind, title] of [['channel', 'Channels'], ['peer', 'Private conversations']]) {
          const subheading = node('h4', title), list = node('ul'), empty = node('p', 'None yet.');
          list.dataset.catalogKind = kind; list.setAttribute('aria-label', title + ' on ' + server.label);
          group.lists.set(kind, list); group.empty.set(kind, empty); section.append(subheading, list, empty);
        }
        const join = node('details'); join.className = 'catalog-join'; join.append(node('summary', 'Join a channel'));
        group.join = join; section.append(join); groups.set(server.key, group); catalog.append(section);
      }
      for (const kind of ['channel', 'peer']) {
        const source = kind === 'channel' ? rows : peerRows;
        const order = server.conversations.filter(c => c.kind === kind).map(c => {
          const item = source.get(c.id); if (!item) return null;
          const link = item.querySelector('a');
          // Keep the destination and accessible server context while showing the compact target.
          link.setAttribute('aria-label', server.label + ' / ' + c.target); link.title = server.label + ' / ' + c.target;
          if (link.textContent !== c.target) link.textContent = c.target;
          if (c.id === selectedConversation) link.setAttribute('aria-current', 'page'); else link.removeAttribute('aria-current');
          item.dataset.serverKey = server.key;
          const unread = item.querySelector('[data-count]');
          if (unread) {
            const count = unread.dataset.count;
            if (unread.textContent !== count) unread.textContent = count;
            unread.setAttribute('aria-label', count + ' unread');
          }
          const member = item.querySelector('[data-membership-channel]');
          if (member) member.dataset.membershipState = c.membership?.state || (member.textContent === 'Joined' ? 'joined' : '');
          return item;
        }).filter(Boolean);
        const list = group.lists.get(kind); list.setAttribute('aria-label', (kind === 'channel' ? 'Channels' : 'Private conversations') + ' on ' + server.label);
        arrange(list, order); group.empty.get(kind).hidden = !!order.length;
      }
      const join = joinItems.get(server.key);
      if (join && join.parentElement !== group.join) group.join.append(join);
      group.join.hidden = !join;
    }
    for (const [key, group] of groups) if (!present.has(key)) { group.section.remove(); groups.delete(key); }
    arrange(catalog, servers.map(server => groups.get(server.key).section));
    // The unchanged SSR lists remain the fallback when scripts are unavailable.
    for (const element of [list, peers, joins, document.getElementById('peers-empty')]) if (element) element.hidden = true;
    for (const element of [list, peers]) {
      const section = element?.closest('section');
      if (section) section.hidden = true;
    }
  };
  let stopped = false, accountEpoch = null, state = null, readChannel = null, settingsRequest = null;
  let fetchingSettings = false, settingsNeeded = false, settingsKey = null, settingsTimer = null, settingsFailures = 0, settingsVersion = 0;
  const tokens = new Map(Array.from(serverList?.children || [], row => [row.dataset.serverKey, row.dataset.editRevision]));
  const retrySettings = node('button', 'Retry saved settings'); retrySettings.type = 'button'; retrySettings.hidden = true;
  if (serverList) serverList.after(retrySettings);
  retrySettings.onclick = () => { settingsFailures = 0; settingsNeeded = true; retrySettings.hidden = true; fetchSettings(); };
  const membershipText = membership => ({joined: 'Joined', refused: 'Join refused: ' + membership.reason,
    leaving: 'Leaving', archived: 'Archived', stopped: 'Server stopped'})[membership.state] ||
    (membership.reason ? 'Joining: ' + membership.reason + ' Retrying automatically.' : 'Joining');
  const label = server => { const span = node('span', server.label); span.dataset.serverLabel = server.key; return span; };
  const joinForm = (server, channel) => {
    const form = node('form'); form.method = 'post'; form.action = '/join';
    const group = node('fieldset');
    group.append(node('legend', channel ? 'Retry ' + channel.name : 'Join a channel')); form.append(group);
    for (const [name, value] of Object.entries({csrf, server: server.key, ...(channel ? {name: channel.name} : {})})) {
      const input = node('input'); input.type = 'hidden'; input.name = name; input.value = value; group.append(input);
    }
    if (channel) { form.dataset.joinChannel = channel.id; form.hidden = channel.membership.state !== 'refused'; }
    else {
      const text = node('label', 'Channel '), input = node('input'); input.name = 'name'; input.required = true;
      input.autocomplete = 'off'; text.append(input); const paragraph = node('p'); paragraph.append(text); group.append(paragraph);
    }
    const text = node('label', 'Channel key (optional) '), key = node('input'); key.type = 'password'; key.name = 'key'; key.autocomplete = 'off';
    text.append(key); const paragraph = node('p'); paragraph.append(text); group.append(paragraph);
    const button = node('button', channel ? 'Retry join' : 'Join'); button.type = 'submit'; group.append(button); return form;
  };
  const serverRow = key => Array.from(serverList?.children || []).find(row => row.dataset.serverKey === key);
  const updateSettings = (row, server) => {
    const fields = row.querySelector('form[action="/server/edit"]').elements;
    const commands = fields.startup_commands;
    if (commands.value === commands.defaultValue || commands.value === server.startup_commands) {
      commands.value = commands.defaultValue = server.startup_commands; fields.startup_revision.value = server.startup_revision;
    }
    row.querySelector('[data-password-status]').textContent = server.password_set ? 'Set' : 'Not set';
    if (!fields.server_password.value && !fields.clear_password.checked) fields.password_revision.value = server.password_revision;
    row.querySelector('[data-nickserv-password-status]').textContent = server.nickserv_password_set ? 'Set' : 'Not set';
    if (!fields.nickserv_password.value && !fields.clear_nickserv_password.checked && fields.nickserv_account.value === fields.original_nickserv_account.value) {
      fields.nickserv_account.value = fields.original_nickserv_account.value = server.nickserv_account;
      fields.nickserv_revision.value = server.nickserv_revision;
    }
    for (const [name, saved] of Object.entries(server.settings)) {
      const input = fields.namedItem(name), original = fields.namedItem('original_' + name);
      const current = name === 'tls' ? (input.checked ? '1' : '0') : input.value;
      if (current !== original.value && current !== saved) continue;
      if (name === 'tls') input.checked = saved === '1'; else input.value = saved;
      original.value = saved;
    }
    const {host, port, tls, nickname} = server.settings;
    row.querySelector('[data-endpoint]').textContent = host + ':' + port + (tls === '1' ? ' (TLS)' : ' (plain TCP)');
    row.querySelector('[data-preferred-nick]').textContent = nickname;
  };
  const updateCatalog = () => {
    if (!state || stopped) return;
    const before = history?.getBoundingClientRect().top;
    const counts = new Map(state.unread.conversations.map(row => [row.conversation, row.count]));
    const order = [], peerOrder = [];
    let needSettings = false;
    for (const server of state.servers) {
      const row = serverRow(server.key);
      if (serverList && (!row || tokens.get(server.key) !== server.edit_revision)) needSettings = true;
      if (row) {
        const status = row.querySelector('[data-connection-status]'); status.dataset.state = server.connection.state;
        status.textContent = ({stopped: 'Stopped', connecting: 'Connecting', connected: 'Connected', waiting_to_retry: 'Waiting to retry', needs_attention: 'Needs attention'})[server.connection.state];
        row.querySelector('[data-connection-diagnostic]').textContent = server.connection.diagnostic;
        row.querySelector('[data-connection-choice]').textContent = server.desired_connection ? 'Connect on startup' : 'Stopped';
        const retry = row.querySelector('[data-server-retry]'); retry.hidden = !server.connection.retry_eligible;
        retry.elements.retry_token.value = server.connection.retry_token;
        const name = row.querySelector('input[name="display_name"]');
        if (name.defaultValue !== server.name) { if (name.value === name.defaultValue) name.value = server.name; name.defaultValue = server.name; }
      }
      if (joins && !joinItems.has(server.key)) {
        const item = node('div'); item.dataset.serverJoin = server.key; const title = node('h3', 'Join on ');
        title.append(label(server)); item.append(title, joinForm(server)); joins.append(item); joinItems.set(server.key, item);
      }
      for (const conversation of server.conversations) {
        if (conversation.kind === 'peer') {
          if (!peers) continue;
          const count = counts.get(conversation.id) || '0';
          let item = peerRows.get(conversation.id);
          if (!item) {
            item = node('li'); item.dataset.conversationId = conversation.id;
            const link = node('a'); link.href = '/history?conversation=' + conversation.id;
            link.append(label(server), document.createTextNode(' / '), node('span', conversation.target));
            const unread = node('span'); unread.dataset.unreadConversation = conversation.id;
            item.append(link, document.createTextNode(' '), unread); peerRows.set(conversation.id, item);
          }
          const unread = item.querySelector('[data-unread-conversation]');
          unread.dataset.count = count; unread.textContent = 'Unread: ' + count; peerOrder.push(item);
          continue;
        }
        if (conversation.kind !== 'channel' || !list) continue;
        const channel = {...conversation, name: conversation.target};
        const count = counts.get(channel.id) || '0'; let item = rows.get(channel.id);
        if (unreadOnly && count === '0') { if (item) { item.remove(); rows.delete(channel.id); } continue; }
        if (!item) {
          item = node('li'); item.dataset.channelId = channel.id;
          const link = node('a'); link.href = '/history?conversation=' + channel.id; const channelName = node('span', channel.name); channelName.dataset.channelName = '';
          link.append(label(server), document.createTextNode(' / '), channelName);
          const unread = node('span'); unread.dataset.unreadChannel = channel.id;
          item.append(link, document.createTextNode(' '), unread);
          if (!unreadOnly) {
            const member = node('span'); member.dataset.membershipChannel = channel.id;
            item.append(document.createTextNode(' '), member, joinForm(server, channel));
          }
          rows.set(channel.id, item);
        }
        const unread = item.querySelector('[data-unread-channel]');
        if (unread.dataset.count !== count) { unread.dataset.count = count; unread.textContent = 'Unread: ' + count; }
        if (!unreadOnly) {
          const member = item.querySelector('[data-membership-channel]'), text = membershipText(channel.membership);
          if (member.textContent !== text) member.textContent = text;
          item.querySelector('[data-join-channel]').hidden = channel.membership.state !== 'refused';
        }
        order.push(item);
      }
    }
    if (serverList) {
      const order = state.servers.map(server => serverRow(server.key)).filter(Boolean);
      for (const [index, row] of order.entries()) if (serverList.children[index] !== row) serverList.insertBefore(row, serverList.children[index] || null);
    }
    if (list) {
      const present = new Set(order);
      for (const [id, row] of rows) if (!present.has(row)) { row.remove(); rows.delete(id); }
      if (!catalog) arrange(list, order);
      list.dataset.unreadRevision = state.unread.revision;
      if (unreadOnly) document.getElementById('unread-empty').hidden = !!order.length;
    }
    if (peers) {
      const present = new Set(peerOrder);
      for (const [id, row] of peerRows) if (!present.has(row)) { row.remove(); peerRows.delete(id); }
      if (!catalog) arrange(peers, peerOrder);
      document.getElementById('peers-empty').hidden = !!peerOrder.length;
    }
    groupCatalog(state.servers);
    const profiles = new Map(state.servers.map(server => [server.key, server]));
    for (const text of document.querySelectorAll('[data-server-label]')) {
      const server = profiles.get(text.dataset.serverLabel); if (server && text.textContent !== server.label) text.textContent = server.label;
    }
    // Preserve the reading position in the legacy window-scrolling history view.
    if (history && before < window.innerHeight) { const shift = history.getBoundingClientRect().top - before; if (shift) window.scrollBy(0, shift); }
    if (needSettings) {
      const key = JSON.stringify(state.servers.map(server => [server.key, server.edit_revision]));
      if (key !== settingsKey) {
        settingsKey = key; settingsFailures = 0; settingsNeeded = true;
        clearTimeout(settingsTimer); retrySettings.hidden = true;
      }
      if (settingsNeeded) fetchSettings();
    } else { clearTimeout(settingsTimer); retrySettings.hidden = true; }
  };
  const fetchSettings = async () => {
    if (stopped || !serverList || fetchingSettings || !settingsNeeded) return;
    fetchingSettings = true; settingsNeeded = false;
    const version = settingsVersion, selectedEpoch = accountEpoch, selected = new Map(state.servers.map(server => [server.key, server.edit_revision]));
    const controller = new AbortController(); settingsRequest = controller;
    const deadline = setTimeout(() => controller.abort(), 15000);
    let applied = false, failed = false;
    try {
      const response = await fetch('/unread?settings=1&known_servers=0&known_through=0', {cache: 'no-store', signal: controller.signal});
      if (stopped || version !== settingsVersion) return;
      if (controller.signal.aborted) throw new Error('Saved settings request timed out.');
      if (response.status === 401) { window.SudaLive.expire(); return; }
      if (!response.ok) throw new Error('Saved settings are unavailable.');
      const result = await response.json();
      if (stopped || version !== settingsVersion || accountEpoch !== selectedEpoch || result.unread_scope !== scope) return;
      if (controller.signal.aborted) throw new Error('Saved settings request timed out.');
      const current = new Map(state.servers.map(server => [server.key, server.edit_revision]));
      for (const server of result.server_names) {
        if (current.get(server.key) !== selected.get(server.key) || server.edit_revision !== selected.get(server.key) ||
            tokens.get(server.key) === server.edit_revision) continue;
        let row = serverRow(server.key);
        if (!row) {
          // Management forms come only from the authenticated HTTPS editor, never from IRC or WS text.
          const template = document.createElement('template'); template.innerHTML = server.row_html;
          row = template.content.firstElementChild; serverList.append(row);
        }
        updateSettings(row, server); tokens.set(server.key, server.edit_revision); applied = true;
      }
    } catch (_) { failed = !stopped && version === settingsVersion; }
    finally {
      clearTimeout(deadline); if (settingsRequest === controller) settingsRequest = null; fetchingSettings = false;
      if (stopped) return;
      if (version !== settingsVersion) { if (settingsNeeded) fetchSettings(); return; }
      if (applied) updateCatalog();
      // Retry only this invalidation, with a bounded budget. A newer account token starts its own refresh.
      if (settingsNeeded) fetchSettings();
      else if (failed) {
        if (++settingsFailures < 3) settingsTimer = setTimeout(() => { settingsNeeded = true; fetchSettings(); }, 1500 * 2 ** (settingsFailures - 1));
        else retrySettings.hidden = false;
      }
    }
  };
  const updateMentions = () => {
    if (!mentions || !state) return;
    const existing = new Map(Array.from(mentions.children, row => [row.dataset.messageId, row]));
    const profiles = new Map(state.servers.map(server => [server.key, server]));
    const present = new Set();
    for (const [index, entry] of state.mentions.entries.entries()) {
      present.add(entry.message); let row = existing.get(entry.message);
      if (!row) { row = node('li'); row.dataset.messageId = entry.message; row.dataset.channelId = entry.conversation; row.append(node('a')); }
      const server = profiles.get(entry.server), channel = server?.conversations.find(channel => channel.kind === 'channel' && channel.id === entry.conversation);
      const link = row.firstElementChild; link.href = entry.target;
      let action = entry.text.startsWith('\x01') ? entry.text.slice(1).replace(/\x01$/, '') : null;
      const preview = action !== null && !action.includes('\x01') && /^ACTION(?: |$)/i.test(action) ? '* ' + entry.sender + action.slice(6) : entry.sender + ': ' + entry.text;
      const text = (server?.label || entry.server) + ' / ' + (channel?.target || '') + ' — ' + preview;
      if (link.textContent !== text) link.textContent = text;
      if (mentions.children[index] !== row) mentions.insertBefore(row, mentions.children[index] || null);
    }
    for (const [id, row] of existing) if (!present.has(id)) row.remove();
    document.getElementById('mentions-empty').hidden = !!mentions.children.length;
    const older = document.getElementById('older-mentions'), last = state.mentions.entries.at(-1);
    older.hidden = !state.mentions.more || !last;
    if (!older.hidden) older.href = '/mentions?before=' + last.message; else older.removeAttribute('href');
  };
  const applyRead = result => {
    if (stopped || !state || result.unread_scope !== scope || result.epoch !== accountEpoch ||
        !window.SudaLive.acceptUnread(result.unread_revision)) return;
    const channel = state.unread.conversations.find(row => row.conversation === result.conversation);
    if (channel && compare(result.read_position, channel.read_position) >= 0) {
      channel.read_position = result.read_position; channel.count = result.unread;
      state.unread.revision = result.unread_revision;
      state.mentions.entries = state.mentions.entries.filter(entry => entry.conversation !== result.conversation || compare(entry.message, result.read_position) > 0);
      updateCatalog(); updateMentions();
    }
  };
  const connectReadChannel = () => {
    if (scope && typeof BroadcastChannel !== 'undefined') {
      try { readChannel = new BroadcastChannel('sudagureum:read:' + scope); } catch (_) {}
    }
    if (readChannel) readChannel.onmessage = event => {
      const result = event.data, decimal = value => typeof value === 'string' && /^(0|[1-9][0-9]*)$/.test(value);
      if (result && decimal(result.conversation) && decimal(result.read_position) && decimal(result.unread) && decimal(result.unread_revision)) applyRead(result);
    };
  };
  if (catalog) {
    const servers = new Map(Array.from(joinItems, ([key, item]) => [key, {key, label: item.querySelector('[data-server-label]').textContent, conversations: []}]));
    for (const [kind, source] of [['channel', rows], ['peer', peerRows]]) for (const [id, item] of source) {
      const serverLabel = item.querySelector('[data-server-label]'), key = serverLabel.dataset.serverLabel;
      if (!servers.has(key)) servers.set(key, {key, label: serverLabel.textContent, conversations: []});
      const target = item.querySelector('a').textContent.slice(serverLabel.textContent.length).replace(/^\s*\/\s*/, '').trim();
      servers.get(key).conversations.push({id, kind, target});
    }
    groupCatalog(Array.from(servers.values()));
  }
  connectReadChannel();
  document.addEventListener('sudagureum:unread', event => {
    applyRead(event.detail);
    if (!stopped && readChannel && event.detail.unread_scope === scope) readChannel.postMessage(event.detail);
  });
  const stop = () => { stopped = true; ++settingsVersion; clearTimeout(settingsTimer); if (settingsRequest) settingsRequest.abort(); if (readChannel) { readChannel.close(); readChannel = null; } };
  window.addEventListener('pagehide', stop);
  document.querySelectorAll('form[action="/logout"]').forEach(form => form.addEventListener('submit', stop));
  document.addEventListener('sudagureum:resume', () => { stopped = false; settingsKey = null; connectReadChannel(); });
  const status = document.getElementById('web-status') || node('p');
  if (!status.id && !history) { status.id = 'web-status'; status.setAttribute('role', 'status'); document.body.prepend(status); }
  document.addEventListener('sudagureum:transport', event => {
    if (event.detail.startsWith('Session expired')) stop();
    if (!history) status.textContent = event.detail;
  });
  const before = mentions && new URLSearchParams(window.location.search).get('before');
  window.SudaLive.subscribe('account', before ? {mentions_before: before} : {}, data => {
    if (stopped || data.scope !== scope) return;
    if (accountEpoch !== data.epoch) { accountEpoch = data.epoch; state = null; }
    const accepted = window.SudaLive.acceptUnread(data.state.unread.revision);
    if (!state || accepted) state = data.state;
    else state = {...data.state, unread: state.unread, mentions: state.mentions};
    updateCatalog(); updateMentions(); if (!history) status.textContent = 'Live updates are connected.';
  });
})();
