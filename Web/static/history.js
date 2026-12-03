'use strict';
const ircNicknameColors = ['01', '02', '03', '04', '05', '06', '10', '14'];
function colorNickname(label) {
  const nickname = label.textContent.replace(/^[@+]+/, '').normalize('NFC').toLowerCase();
  if (!nickname) { label.removeAttribute('data-nickname-color'); return; }

  let hash = 2166136261;
  for (const character of nickname) hash = Math.imul(hash ^ character.codePointAt(0), 16777619);
  label.dataset.nicknameColor = ircNicknameColors[(hash ^ (hash >>> 16)) & 7];
}

function foldIrcNickname(text, mapping) {
  if (!['ascii', 'rfc1459', 'rfc1459-strict', 'strict-rfc1459'].includes(mapping)) return text;
  return text.replace(/[A-Z\[\]\\^]/g, character => {
    if (character >= 'A' && character <= 'Z') return character.toLowerCase();
    if (mapping === 'ascii') return character;
    if (character === '^') return mapping === 'rfc1459' ? '~' : character;
    return {'[': '{', ']': '}', '\\': '|'}[character];
  });
}

function memberMenu(nickname, history = false) {
  const menu = document.createElement('details');
  menu.className = 'member-menu';
  const trigger = document.createElement('summary');
  trigger.className = history ? 'history-nickname' : 'member-nickname';
  trigger.textContent = nickname;
  if (!history) trigger.title = nickname;
  trigger.setAttribute('role', 'button');
  trigger.setAttribute('aria-label', 'Actions for ' + nickname + (history ? ' in history' : ''));
  trigger.setAttribute('aria-haspopup', 'menu');
  trigger.setAttribute('aria-expanded', 'false');
  const options = document.createElement('div');
  options.setAttribute('role', 'menu');
  options.setAttribute('aria-label', 'Actions for ' + nickname);
  menu.append(trigger, options);
  return menu;
}

function memberMenuOptions(options, nickname, kind = 'roster') {
  if (kind !== 'roster') {
    const description = document.createElement('p');
    description.className = 'member-menu-context';
    description.setAttribute('role', 'presentation');
    description.textContent = (kind === 'current' ? 'Current member: ' : kind === 'reply' ? 'Private conversation with ' : 'Message address: ') + nickname;
    options.append(description);
  }
  const add = (label, name, action) => {
    const button = document.createElement('button');
    button.type = 'button'; button.tabIndex = -1;
    button.textContent = label; button.setAttribute('role', 'menuitem');
    if (name) button.setAttribute('aria-label', name);
    if (action) button.dataset.channelAction = action;
    button.disabled = true;
    options.append(button);
    return button;
  };
  if (kind === 'reply') {
    add('Reply', 'Reply to ' + nickname).className = 'member-reply';
    return;
  }
  if (kind !== 'address')
    add('WHOIS', 'Look up ' + nickname).className = 'member-whois';
  add('Message', 'Message ' + nickname).className = 'member-message';
  if (kind === 'address') return;
  for (const [action, label] of [['+v', 'Grant voice'], ['-v', 'Revoke voice'], ['+o', 'Grant operator'], ['-o', 'Revoke operator'], ['kick', 'Kick']])
    add(label, '', action);
}

(() => {
  const form = document.getElementById('composer');
  if (!form) return;
  const conversation = form.elements.conversation.value, kind = form.dataset.kind;
  const channel = kind === 'channel' ? conversation : null;
  const latestUrl = form.dataset.latest;
  const draft = document.getElementById('draft');
  const send = document.getElementById('send');
  const feedback = document.getElementById('send-status');
  const availability = document.getElementById('send-availability');
  const notices = document.getElementById('composer-notices');
  const channelFeedback = document.getElementById('channel-feedback');
  const table = document.getElementById('history-messages');
  const attemptBody = document.getElementById('history-attempts');
  const collection = document.getElementById('collection');
  const topic = document.getElementById('channel-topic');
  const liveStatus = document.getElementById('live-status');
  const showLive = text => {
    liveStatus.textContent = text;
    liveStatus.className = text === 'History is up to date.' ? 'visually-hidden' : '';
  };
  const arrivals = document.getElementById('new-messages');
  const earlier = table.dataset.earlier === 'true';
  let following = !earlier, unread = 0, unreadNotices = 0, latestNoticeArrival = null;
  const log = document.getElementById('history-log');
  const visibleLog = () => {
    const view = window.visualViewport;
    const bounds = {top: Math.max(0, view?.offsetTop || 0), left: Math.max(0, view?.offsetLeft || 0),
      bottom: Math.min(window.innerHeight, view ? view.offsetTop + view.height : window.innerHeight),
      right: Math.min(window.innerWidth, view ? view.offsetLeft + view.width : window.innerWidth)};
    // Overflow clips at the client box, including when a containing scroller moves the log.
    for (let node = log; node; node = node.parentElement) {
      const style = getComputedStyle(node), rect = node.getBoundingClientRect();
      const top = rect.top + node.clientTop, left = rect.left + node.clientLeft;
      if (node === log || /^(auto|scroll|hidden|clip|overlay)$/.test(style.overflowY)) {
        bounds.top = Math.max(bounds.top, top); bounds.bottom = Math.min(bounds.bottom, top + node.clientHeight);
      }
      if (node === log || /^(auto|scroll|hidden|clip|overlay)$/.test(style.overflowX)) {
        bounds.left = Math.max(bounds.left, left); bounds.right = Math.min(bounds.right, left + node.clientWidth);
      }
    }
    return bounds;
  };
  const atLiveEnd = () => log.scrollHeight - log.scrollTop - log.clientHeight <= 8;
  const showArrivals = () => {
    const messages = unread ? 'New messages (' + unread + ')' : '';
    const notices = unreadNotices ? 'New notices (' + unreadNotices + ')' : '';
    arrivals.textContent = [messages, notices].filter(Boolean).join(' · ');
    arrivals.hidden = !unread && !unreadNotices;
  };
  const capturePosition = () => {
    const bounds = visibleLog();
    for (const element of [...table.tBodies[0].children, ...attemptBody.children]) {
      const row = element.getBoundingClientRect();
      if (row.bottom > bounds.top && row.top < bounds.bottom)
        return {element, id: element.dataset.archiveId, top: row.top, scrollTop: log.scrollTop};
    }
    return {scrollTop: log.scrollTop};
  };
  const restorePosition = position => {
    if (!position) return;
    const row = position.element?.isConnected ? position.element : position.id && document.getElementById('message-' + position.id);
    if (row) log.scrollTop += row.getBoundingClientRect().top - position.top;
    else log.scrollTop = position.scrollTop;
  };
  const scrollToEnd = () => { log.scrollTop = log.scrollHeight; };
  log.addEventListener('scroll', () => {
    if (earlier) return;
    reassessReading();
  }, {passive: true});
  arrivals.addEventListener('click', () => {
    if (earlier) { window.location.assign(latestUrl); return; }
    following = true;
    scrollToEnd();
    const lastArchive = table.tBodies[0].lastElementChild;
    if (attemptBody.lastElementChild && lastArchive && !visibleBoundary())
      log.scrollTop += lastArchive.getBoundingClientRect().bottom - visibleLog().bottom;
    reassessReading();
  });
  const exactTarget = () => {
    const id = window.location.hash.slice(1);
    if (!/^message-[1-9][0-9]*$/.test(id)) return;
    const row = document.getElementById(id);
    if (row && table.contains(row)) {
      const bounds = log.getBoundingClientRect();
      log.scrollTop += row.getBoundingClientRect().top - bounds.top - 8;
    }
  };
  window.addEventListener('hashchange', exactTarget);
  if (earlier) requestAnimationFrame(exactTarget);
  else scrollToEnd();
  const draftKey = (server, kind, id) => 'SudaGureumDraft:0.9:' + JSON.stringify([form.dataset.account, server, kind, id]);
  const storageKey = draftKey(form.dataset.server, kind, conversation);
  let pending = null, lastAttempt = null, revision = 0, stopped = false, available = false, posting = false;
  let selection = null, serverReady = false, controlPosting = false, conversationPosition = null;
  let joinPosting = false;
  let channelControlJoin = null, lastChannelJoin = null, retiredChannelJoin = false, knownTopic = null;
  const retiredChannelJoins = new Set();
  let selectedServer = null, membershipState = null, expectedSelection = null;
  let accountEpoch = null, conversationEpoch = null, transportLost = false, stoppedReason = null;
  // A conversation can arrive before its account snapshot, or outlive an IRC disconnect.
  // Only fresh, matching views of both streams permit dispatch.
  const selectedReady = () => !!selection && serverReady && accountEpoch === conversationEpoch && !retiredChannelJoin;
  const messageReady = () => selectedReady() && available;
  let noticePosting = false;
  const noticeReady = () => !!selection && serverReady && accountEpoch === conversationEpoch;
  const channelReady = () => selectedReady() && channelControlJoin;
  const joinTypes = () => serverReady ? selectedServer?.connection?.channel_types : null;
  const isJoinCommand = text => /^\/join(?=[\x00-\x20\s\p{White_Space}]|$)/iu.test(text);
  const persistentDraft = text => isJoinCommand(text) ? '' : text;
  const warningText = document.createElement('p'), serverAction = document.createElement('a');
  const rejoinAction = document.createElement('button'), retryJoin = document.createElement('a');
  serverAction.href = '/servers'; serverAction.textContent = 'Manage server connection';
  rejoinAction.type = 'button'; rejoinAction.textContent = 'Rejoin channel';
    retryJoin.href = '/channels#retry-join-' + conversation; retryJoin.textContent = 'Review channel join';
  notices?.append(warningText, serverAction, rejoinAction, retryJoin);
  rejoinAction.addEventListener('click', () => {
    const rejoin = document.getElementById('rejoin-channel');
    if (!rejoin || rejoin.hidden) return;
    const details = rejoin.closest('details');
    if (details) details.open = true;
    document.dispatchEvent(new CustomEvent('sudagureum:visibility'));
    (rejoin.querySelector('input[name="key"]') || rejoin.querySelector('button')).focus();
  });
  const updateNotices = () => {
    if (!notices) return;
    const warnings = [], connection = selectedServer?.connection;
    const server = selectedServer?.label || selectedServer?.name || form.dataset.server;
    if (connection?.state === 'connecting') warnings.push('Connecting to ' + server + '.');
    if (['stopped', 'waiting_to_retry', 'needs_attention'].includes(connection?.state))
      warnings.push('Disconnected from ' + server + '.');
    const serverWarning = warnings.length > 0;
    if (serverWarning) {
      warnings.push('Connection state: ' + connection.state + '.');
      if (connection.diagnostic) warnings.push(connection.diagnostic);
    }
    if (membershipState?.state === 'archived')
      warnings.push('You left ' + form.dataset.target + '. Rejoin to send messages.');
    else if (membershipState?.state === 'refused')
      warnings.push('Join refused' + (membershipState.reason ? ': ' + membershipState.reason : '.'));
    else if (membershipState && membershipState.state !== 'joined') {
      warnings.push(({joining: 'Joining ' + form.dataset.target + '.', leaving: 'Leaving ' + form.dataset.target + '.',
        stopped: 'Channel membership stopped.'})[membershipState.state] || 'Checking channel membership.');
      if (membershipState.reason) warnings.push(membershipState.reason);
    }
    const text = warnings.join(' ');
    if (warningText.textContent !== text) warningText.textContent = text;
    if ((document.activeElement === serverAction && !serverWarning) ||
        (document.activeElement === rejoinAction && membershipState?.state !== 'archived') ||
        (document.activeElement === retryJoin && membershipState?.state !== 'refused')) draft.focus();
    serverAction.hidden = !serverWarning;
    rejoinAction.hidden = membershipState?.state !== 'archived';
    retryJoin.hidden = membershipState?.state !== 'refused';
    notices.hidden = !text;
  };
  const updateAvailability = () => {
    availability.textContent = stoppedReason || (stopped ? 'Sending is stopped. Your draft remains editable.' : isJoinCommand(draft.value) ?
      typeof joinTypes() === 'string' ? '' : 'Waiting for this IRC server’s channel types. Your draft remains editable.' :
      !selection || !selectedServer || accountEpoch !== conversationEpoch ?
      transportLost ? 'Live updates are unavailable. Your draft remains editable.' : 'Checking conversation availability. Your draft remains editable.' : messageReady() ? '' : !serverReady ?
      'Waiting for the IRC connection. Your draft remains editable.' : kind === 'channel' ?
      'Waiting for confirmed channel entry. Your draft remains editable.' :
      'Private reply unavailable. The saved destination and history remain unchanged; your draft remains editable.');
    availability.hidden = !availability.textContent;
  };
  const leaveForm = document.getElementById('leave-channel');
  const retiredLeaveRevisions = new Set();
  const hasLeaveMembership = target => leaveForm && !leaveForm.hidden && target === conversation;
  const isWhoisCommand = text => /^\/whois(?: |$)/i.test(text);
  const localCommands = new Map([
    ['names', argument => {
      if (argument.trim()) throw new Error('Use /names without arguments.');
      if (kind !== 'channel') throw new Error('Members are available in channel conversations.');
      if (window.SudaRevealMembers) window.SudaRevealMembers(draft);
      else document.getElementById('members-heading').focus();
    }]
  ]);
  const matchLocalCommand = text => {
    const match = /^\/([a-z]+)(?:[ \t]+([\s\S]*))?$/i.exec(text);
    const run = match && localCommands.get(match[1].toLowerCase());
    return run ? {run, argument: match[2] || ''} : null;
  };
  const parseComposer = text => {
    if (!text.startsWith('/')) return {operation: 'submission.send', payload: text};
    if (text.startsWith('//')) return {operation: 'submission.send', payload: text.slice(1)};
    if (isJoinCommand(text)) {
      const names = text.slice(5).split(/[ \t]+/).filter(Boolean);
      const name = names[0];
      if (!/^\/join[ \t]/i.test(text) || names.length !== 1 || /[\x00-\x20\x7f,:\s\p{White_Space}]/u.test(name) ||
          /[\uD800-\uDFFF]/u.test(name) ||
          new TextEncoder().encode('JOIN :' + name + '\r\n').length > 512)
        throw new Error('Use /join with one channel name. Enter keys in the protected join or retry form on Channels.');
      const types = joinTypes();
      if (typeof types !== 'string') throw new Error('Wait for this IRC server’s channel types before joining.');
      if (name.length < 2 || !types.includes(name[0])) throw new Error('Enter one valid channel name for this IRC server.');
      return {operation: 'channel.join', name};
    }
    const match = /^\/([^ ]+)(?: ([\s\S]*))?$/.exec(text);
    if (!match) throw new Error('Enter a supported command or use // for a literal slash.');
    const command = match[1].replace(/[A-Z]/g, c => c.toLowerCase()), argument = match[2] || '';
    if (command === 'part') {
      if (!/^ *$/.test(argument)) throw new Error('Use /part without arguments.');
      return {operation: 'channel.part'};
    }
    if (command === 'whois') {
      const names = argument.split(' ').filter(Boolean);
      if (names.length !== 1 || !validNick(names[0])) throw new Error('Use /whois Nick with one valid nickname.');
      return {operation: 'members.whois', nickname: names[0]};
    }
    if (command === 'mode') {
      const parts = /^([+-][vo]) +([^ ]+)$/.exec(argument);
      if (!parts) throw new Error('Use /mode +v, -v, +o or -o followed by one current nickname.');
      return {operation: 'channel.role', mode: parts[1], ...memberForCommand(parts[2])};
    }
    if (command === 'invite') {
      const nicknames = argument.split(' ').filter(Boolean);
      if (nicknames.length !== 1 || !validNick(nicknames[0])) throw new Error('Enter one valid nickname to invite.');
      return {operation: 'channel.invite', nickname: nicknames[0]};
    }
    if (command === 'kick') {
      const parts = /^([^ ]+)(?: ([\s\S]*))?$/.exec(argument.replace(/^ +/, ''));
      if (!parts || /[\0\r\n\x01]/.test(parts[2] || '')) throw new Error('Enter one current nickname and an optional kick reason.');
      return {operation: 'channel.kick', ...memberForCommand(parts[1]), reason: parts[2] || ''};
    }
    if (command === 'query') {
      const names = argument.split(' ').filter(Boolean);
      if (names.length !== 1 || !validNick(names[0])) throw new Error('Enter one valid destination nickname.');
      return {operation: 'peer.query', nickname: names[0]};
    }
    if (command === 'notice') {
      const parts = /^ *([^ ]+) ([\s\S]+)$/.exec(argument);
      const types = joinTypes() ?? '#&+!';
      const channelTarget = parts && parts[1].length > 1 && types.includes(parts[1][0]);
      if (!parts || (!channelTarget && !validNick(parts[1])) || /[\x00-\x20\x7f,\s*?:]/u.test(parts[1]) || /[\0\r\n\x01]/.test(parts[2]) ||
          /[\uD800-\uDFFF]/u.test(parts[1] + parts[2]) ||
          new TextEncoder().encode('NOTICE ' + parts[1] + ' :' + parts[2] + '\r\n').length > 512)
        throw new Error('Enter /notice Nick text or /notice #channel text within the IRC byte limit.');
      return {operation: 'irc.notice', target: parts[1], text: parts[2]};
    }
    if (command === 'msg') {
      const parts = /^ *([^ ]+) ([\s\S]+)$/.exec(argument);
      if (!parts || !validNick(parts[1]) || !validSend(parts[2], false, parts[1]))
        throw new Error('Enter /msg Nick text within the IRC byte limit, without protocol or CTCP delimiters.');
      return {operation: 'peer.msg', nickname: parts[1], payload: parts[2]};
    }
    if (command === 'topic') {
      if (!argument) return {operation: 'topic.local'};
      if (/[\0\r\n\x01]/.test(argument) || new TextEncoder().encode('TOPIC ' + form.dataset.target + ' :' + argument + '\r\n').length > 512)
        throw new Error('Enter a topic within the IRC byte limit, without protocol or CTCP delimiters.');
      return {operation: 'channel.topic', text: argument};
    }
    if (command === 'me') return {operation: 'submission.action', payload: argument};
    if (command === 'away') {
      if (/[\0\r\n\x01]/.test(argument) || new TextEncoder().encode(argument).length > 504)
        throw new Error('Enter an away reason within the IRC byte limit, without protocol or CTCP delimiters.');
      return {operation: 'irc.away', reason: argument};
    }
    if (command !== 'nick') throw new Error('Unknown command. Use // to send a literal slash.');
    const nicknames = argument.split(' ').filter(Boolean);
    if (nicknames.length !== 1 || !validNick(nicknames[0])) throw new Error('Enter one valid nickname within the IRC byte limit.');
    return {operation: 'irc.nick', nickname: nicknames[0]};
  };
  const validSend = (text, action, target = form.dataset.target) => text && !/[\0\r\n\x01]/.test(text) && !/[\uD800-\uDFFF]/u.test(text) &&
    new TextEncoder().encode('PRIVMSG ' + target + ' :' + text + '\r\n').length + (action ? 9 : 0) <= 512;
  const recoverText = text => text.startsWith('\x01ACTION ') && text.endsWith('\x01') ? '/me ' + text.slice(8, -1) :
    text.startsWith('/') ? '/' + text : text;
  const validNick = text => {
    if (!text || /[\uD800-\uDFFF]/u.test(text) || new TextEncoder().encode(text).length > 504 || /[\u0000-\u0020\u007f-\u009f]/u.test(text)) return false;
    return Array.from(text).every((c, i) => c.codePointAt(0) >= 128 || /[A-Za-z\[\]\\`_^{|}]/.test(c) || i > 0 && /[0-9-]/.test(c));
  };
  const commandRoster = () => {
    const snapshot = window.SudaRoster?.snapshot;
    return snapshot?.state === 'ready' && snapshot.server === form.dataset.server &&
      snapshot.channel === channel && snapshot.generation === selection ? snapshot : null;
  };
  const memberForCommand = nickname => {
    if (!validNick(nickname)) throw new Error('Enter one valid nickname.');
    const snapshot = commandRoster();
    if (!snapshot) {
      const loading = document.getElementById('channel-members')?.dataset.state === 'loading';
      throw new Error(loading ? 'Channel members are loading. Try again when ready.' : 'Live channel members are unavailable.');
    }
    if (!window.SudaRoster.current) throw new Error('Channel members are updating. Try again when ready.');
    const key = foldIrcNickname(nickname, snapshot.case_mapping);
    const matches = snapshot.members.filter(member => foldIrcNickname(member.nickname, snapshot.case_mapping) === key);
    if (matches.length !== 1) throw new Error(matches.length ? 'This nickname matches multiple channel members.' : 'This nickname is not in the current channel roster.');
    const [member] = matches;
    return {membership: snapshot.membership, member: member.member, nickname: member.nickname};
  };
  let cursor = table.dataset.cursor, sendRevision = table.dataset.revision, collectionCursor = collection?.dataset.cursor || '0';
  let topicRevision = topic?.dataset.revision || '0';
  const gapList = document.getElementById('collection-gaps');
  const gaps = new Map(Array.from(gapList?.children || [], node => [node.dataset.gapId, node]));
  const compareIds = (a, b) => a.length - b.length || a.localeCompare(b);
  let lookingUp = false, lookupTimer = null, lookupRetries = 0;
  const checkSubmission = document.getElementById('check-submission');
  let readTimer = null, readFrame = null, reading = false, readFailures = 0;
  let confirmedRead = '0', readRejected = false, liveCaughtUp = false;
  let recovering = false, recoveredIncoming = 0;
  const beginRecovery = () => {
    if (!recovering) recoveredIncoming = 0;
    recovering = true;
  };
  const rows = new Set(Array.from(table.querySelectorAll('[data-archive-id]'), row => row.dataset.archiveId));
  const submissionRows = new Map();
  const save = () => {
    try { sessionStorage.setItem(storageKey, JSON.stringify({draft: persistentDraft(draft.value), pending, lastAttempt, revision})); return true; }
    catch (_) { return false; }
  };
  try {
    const saved = JSON.parse(sessionStorage.getItem(storageKey));
    if (saved) {
      draft.value = persistentDraft(saved.draft || ''); pending = saved.pending || null;
      lastAttempt = saved.lastAttempt || null; revision = saved.revision || 0;
      if (isJoinCommand(saved.draft)) save();
    }
  } catch (_) {}
  const updateSend = () => {
    const control = /^\/(?:nick|away|query|msg)(?: |$)/i.test(draft.value);
    const localTopic = /^\/topic *$/i.test(draft.value), channelControl = /^\/(?:topic|mode|invite|kick)(?: |$)/i.test(draft.value);
    const partCommand = /^\/part(?: |$)/i.test(draft.value);
    const noticeCommand = /^\/notice(?: |$)/i.test(draft.value);
    const ready = noticeCommand ? !pending && !noticePosting && noticeReady() : isWhoisCommand(draft.value) || (isJoinCommand(draft.value) ? typeof joinTypes() === 'string' : !pending && (partCommand ||
      (localTopic ? kind === 'channel' : channelControl ? channelReady() : control ? selectedReady() : messageReady())));
    send.disabled = stopped || (!matchLocalCommand(draft.value) && (controlPosting || joinPosting || !ready));
    const peerOpen = document.getElementById('peer-open');
    if (peerOpen) peerOpen.disabled = stopped || controlPosting || !!pending || !selectedReady();
    updateNotices(); updateAvailability();
    if (commandHelp?.dialog.open) commandHelp.refresh();
    document.dispatchEvent(new CustomEvent('sudagureum:channel-controls'));

  };
  const applyAccount = data => {
    if (stopped) return;
    selectedServer = data.state.servers.find(server => server.key === form.dataset.server) || null;
    accountEpoch = data.epoch;
    const connected = selectedServer?.connection.state === 'connected';
    const lostReady = serverReady && !connected;
    serverReady = connected;
    if (lostReady) {
      // Retire the old join/send authorization even if IRC recovers on this WSS session.
      // A fresh generation rejects queued old deliveries and can arrive before connected.
      if (controlPosting) show('Command unconfirmed. Keep your draft; it will not be replayed.');
      if (lastChannelJoin !== null) retiredChannelJoins.add(lastChannelJoin);
      selection = null; available = false; channelControlJoin = null;
      subscribeConversation();
    }
    updateSend();
  };
  document.addEventListener('sudagureum:account', event => applyAccount(event.detail));
  document.addEventListener('sudagureum:conversation-scope', event => {
    if (event.detail.server !== form.dataset.server || event.detail.conversation !== conversation) return;
    expectedSelection = event.detail.generation;
    clearTimeout(lookupTimer); lookupRetries = 0;
    selection = null; available = false; channelControlJoin = null; membershipState = null; conversationEpoch = null;
    liveCaughtUp = false; updateSend();
  });
  const show = value => { feedback.textContent = value; };
  const commandHelp = configureCommandHelp();
  function configureCommandHelp() {
    const dialog = document.getElementById('composer-help');
    if (!dialog) return null;
    const commandReference = document.getElementById('command-reference');
    const helpTitle = document.getElementById('command-help-title');
    const helpButton = document.getElementById('open-command-help');
    const helpEntries = new Map([...commandReference.querySelectorAll('[data-command]')].map(entry => {
      const availability = document.createElement('p');
      availability.className = 'command-availability';
      entry.append(availability);
      return [entry.dataset.command, {entry, availability}];
    }));
    const helpAvailability = entry => {
      if (kind !== 'channel' && entry.hasAttribute('data-channel-only')) return 'Channel conversations only.';
      const readiness = entry.dataset.readiness;
      if (readiness === 'local') return 'Available here.';
      if (stopped) return 'Unavailable while sending is stopped.';
      if (controlPosting || joinPosting || (pending && readiness !== 'join' && readiness !== 'whois'))
        return 'Wait for the current attempt to finish.';
      if (readiness === 'join') {
        const types = joinTypes();
        if (typeof types !== 'string') return 'Wait for this IRC server’s channel types before joining.';
        return types ? 'Available here.' : 'This IRC server has no accepted channel prefixes.';
      }
      if (readiness === 'leave') {
        if (!hasLeaveMembership(leaveForm?.elements.channel?.value)) return 'No membership to leave in this view.';
        return leaveForm.dataset.membershipRevision ? 'Available for the saved membership.' : 'Refresh the channel before leaving.';
      }
      if (readiness === 'notice') return noticePosting ? 'Wait for the current notice write.' :
        noticeReady() ? 'Available here.' : 'Requires a ready IRC connection and live web session.';
      if (readiness === 'topic' && !channelReady()) return 'View the last known topic here. Editing requires a joined channel.';
      if (!selectedReady()) return 'Requires a ready IRC connection and live web session.';
      if (readiness === 'send' && !messageReady()) return 'Sending is unavailable in this conversation.';
      const usesRoster = readiness === 'member' || readiness === 'whois';
      if ((readiness === 'joined' || usesRoster) && !channelReady()) return 'Requires a joined channel.';
      if (usesRoster && (!commandRoster() || !window.SudaRoster?.current)) return 'Wait for the current member list.';
      return 'Available here.';
    };
    const refresh = () => {
      for (const {entry, availability} of helpEntries.values()) {
        if (entry.hidden) continue;
        const text = helpAvailability(entry);
        if (availability.textContent !== text) availability.textContent = text;
      }
    };
    let helpOpener = null;
    const open = (argument, opener) => {
      const name = argument.trim();
      if (name && name !== '//' && !/^\/?[a-z]+$/i.test(name))
        throw new Error('Use /help or /help with one command name. For the slash escape, use /help //.');
      const key = name === '//' ? name : name.replace(/^\//, '').toLowerCase();
      if (key && !helpEntries.has(key)) throw new Error('Unknown command. Enter /help to list supported commands.');
      for (const [command, {entry}] of helpEntries) entry.hidden = Boolean(key && command !== key);
      refresh();
      helpOpener = opener;
      dialog.showModal();
      helpTitle.focus({preventScroll: true});
      dialog.scrollTop = 0;
    };
    dialog.prepend(commandReference);
    helpTitle.autofocus = true;
    helpButton.hidden = false;
    helpButton.addEventListener('click', () => open('', helpButton));
    document.getElementById('close-command-help').addEventListener('click', () => dialog.close());
    dialog.addEventListener('close', () => helpOpener?.focus({preventScroll: true}));
    for (const event of ['sudagureum:roster', 'sudagureum:roster-stale'])
      document.addEventListener(event, () => { if (dialog.open) refresh(); });
    localCommands.set('help', argument => open(argument, draft));
    const retire = signIn => {
      const returnFocus = dialog.open || document.activeElement === helpButton;
      helpOpener = null;
      helpButton.hidden = true;
      if (dialog.open) dialog.close();
      if (returnFocus) {
        const details = helpButton.closest('details');
        if (details) details.open = false;
        signIn?.focus({preventScroll: true});
      }
    };
    return {dialog, refresh, retire};
  }
  const unknown = 'Send outcome unknown';
  const stop = () => {
    stopped = true; available = false; serverReady = false; selectedServer = null; membershipState = null;
    expectedSelection = selection = channelControlJoin = accountEpoch = conversationEpoch = null;
    clearTimeout(readTimer); clearTimeout(lookupTimer);
    if (readFrame !== null) cancelAnimationFrame(readFrame);
    updateSend();
  };
  window.addEventListener('pagehide', () => { save(); stop(); });
  document.addEventListener('sudagureum:resume', () => {
    stopped = false; stoppedReason = null; joinPosting = false; beginRecovery(); updateSend();
  });
  document.getElementById('sign-out').addEventListener('submit', stop);
  leaveForm?.addEventListener('submit', () => {
    save(); stoppedReason = 'Leaving the channel. Your draft remains editable.'; stop();
  });
  const overlaps = (a, b) => a.top < b.bottom && a.bottom > b.top && a.left < b.right && a.right > b.left;
  const logCovered = () => {
    if (commandHelp?.dialog.open || document.body.dataset.historyCovered === 'true' || log.closest('[inert]')) return true;
    const bounds = visibleLog();
    return Array.from(document.querySelectorAll('dialog[open], #workspace-details[open] .details-content, .member-menu[open] [role="menu"], #member-whois.history-member-whois:not([hidden]), #nickname-completion:not([hidden])'))
      .some(panel => !panel.hidden && overlaps(panel.getBoundingClientRect(), bounds));
  };
  // Auto-follow, arrival indicators and read acknowledgements share the same visible end.
  const rowVisible = row => {
    if (!row || document.visibilityState !== 'visible' || logCovered()) return false;
    const bounds = row.getBoundingClientRect(), viewport = visibleLog();
    return viewport.bottom > viewport.top && viewport.right > viewport.left &&
      bounds.bottom > viewport.top && bounds.top < viewport.bottom && bounds.bottom <= viewport.bottom + 1 &&
      bounds.right > viewport.left && bounds.left < viewport.right;
  };
  const visibleBoundary = () => {
    const last = table.tBodies[0].lastElementChild;
    return last?.dataset.archiveId && rowVisible(last) ? last.dataset.archiveId : null;
  };
  const followingEnd = () => {
    const last = attemptBody.lastElementChild || table.tBodies[0].lastElementChild;
    return following && atLiveEnd() && (!last || rowVisible(last));
  };
  const displayedBoundary = () => {
    if (stopped || readRejected || earlier || !liveCaughtUp) return null;
    // Local attempts may extend the scroll past the newest archived message.
    // Acknowledge that message when it is actually visible, even above the local tail.
    if (!attemptBody.lastElementChild && (!following || !atLiveEnd())) return null;
    let row = table.tBodies[0].lastElementChild;
    while (row?.dataset.entryKind === 'notice') row = row.previousElementSibling;
    return row?.dataset.archiveId && rowVisible(row) ? row.dataset.archiveId : null;
  };
  const queueRead = (delay = 0) => {
    if (stopped || readRejected || reading) return;
    clearTimeout(readTimer);
    readTimer = setTimeout(() => {
      if (readFrame !== null) cancelAnimationFrame(readFrame);
      readFrame = requestAnimationFrame(() => { readFrame = null; acknowledgeDisplayed(); });
    }, delay);
  };
  const reassessReading = () => {
    following = !earlier && atLiveEnd();
    if (following && latestNoticeArrival && rowVisible(document.getElementById('message-' + latestNoticeArrival))) {
      latestNoticeArrival = null; unreadNotices = 0; showArrivals();
    }
    queueRead();
  };
  const acknowledgeDisplayed = async () => {
    const displayed = displayedBoundary();
    if (reading || !displayed) return;
    if (compareIds(displayed, confirmedRead) <= 0) { unread = 0; showArrivals(); return; }
    reading = true;
    let retryDelay = 0;
    const readEpoch = window.SudaLive.epoch;
    try {
      const pendingRead = window.SudaLive.request('conversation.read', {server: form.dataset.server, conversation, displayed});
      // Capture/send while the row is visible, before removing the badge changes the log's height.
      unread = 0; showArrivals();
      const result = await pendingRead;
      if (stopped || readEpoch !== window.SudaLive.epoch || result.epoch !== readEpoch) return;
      if (result.server !== form.dataset.server || result.conversation !== conversation || compareIds(result.read_position, displayed) < 0)
        throw new Error('Reading progress was not confirmed.');
      if (compareIds(result.read_position, confirmedRead) > 0) confirmedRead = result.read_position;
      document.dispatchEvent(new CustomEvent('sudagureum:unread', {detail: {...result, unread_scope: document.getElementById('channel-list').dataset.unreadScope}}));
      readFailures = 0;
    } catch (error) {
      if (error.code && error.code !== 'unavailable') readRejected = true;
      retryDelay = Math.min(1500 * 2 ** Math.min(readFailures++, 4), 30000);
    } finally {
      reading = false;
      const next = displayedBoundary();
      if (next && (unread > 0 || compareIds(next, confirmedRead) > 0)) queueRead(retryDelay);
    }
  };
  const inProgress = state => state === 'pending' || state === 'awaiting_feedback' || state === 'checking';
  const scopedAttempt = attempt => attempt?.server === form.dataset.server && attempt.conversation === conversation;
  const refreshEmpty = () => {
    const empty = document.getElementById('history-empty');
    if (empty) empty.hidden = !!(table.tBodies[0].lastElementChild || attemptBody.lastElementChild);
  };
  const preserveHistory = change => {
    const follow = followingEnd(), position = follow ? null : capturePosition();
    change();
    refreshEmpty();
    if (follow) scrollToEnd(); else restorePosition(position);
    queueRead();
  };
  const recoverDraft = text => { draft.value = text; ++revision; save(); updateSend(); draft.focus(); };
  const readAttempt = id => window.SudaLive.request('submission.get', {server: form.dataset.server, conversation, id});
  const paintOutcome = entry => {
    const {row, detail, result: {id, state}} = entry;
    const warning = ['failed', 'unknown', 'checking'].includes(state);
    const text = state === 'failed' ? 'Send failed' : warning ? unknown :
      state === 'awaiting_feedback' ? 'Waiting for IRC feedback…' : state === 'pending' ? 'Sending…' : '';
    const reason = warning && entry.result.detail && entry.result.detail !== text ? ': ' + entry.result.detail : '';
    row.dataset.sendState = state;
    detail.hidden = !text;
    detail.className = warning ? 'submission-detail' : 'submission-detail visually-hidden';
    if (detail.textContent !== (warning ? '⚠ ' : '') + text + reason) {
      detail.textContent = text + reason;
      if (warning) {
        const icon = node('span', '⚠ '); icon.className = 'submission-warning'; icon.setAttribute('aria-hidden', 'true');
        detail.prepend(icon);
      }
    }
    if (!warning && !entry.restore) return;
    if (!entry.restore) {
      const restore = node('button', 'Use text as draft'), check = node('button', 'Check saved send result');
      restore.type = check.type = 'button'; restore.dataset.recoverId = check.dataset.checkId = id;
      restore.onclick = async () => {
        const restoringRevision = revision, restoringSelection = selection;
        try {
          if (entry.localText !== undefined) { recoverDraft(entry.localText); return; }
          const result = await readAttempt(id);
          if (stopped || revision !== restoringRevision || selection !== restoringSelection || !scopedAttempt(result) || result.id !== id) return;
          recoverDraft(lastAttempt?.id === id ? recoverAttemptText(lastAttempt) : recoverText(result.text));
        } catch (error) { show(error.message); }
      };
      check.onclick = async () => {
        if (pending?.id === id && scopedAttempt(pending)) { lookupRetries = 0; lookupPending(); return; }
        const generation = selection, observed = entry.result;
        try {
          const result = await readAttempt(id);
          if (!stopped && generation === selection && scopedAttempt(result) && result.id === id)
            preserveHistory(() => settle(result, observed));
        } catch (error) { show(error.message); }
      };
      row.cells[2].append(restore, check); entry.restore = restore; entry.check = check;
    }
    entry.restore.hidden = state !== 'failed' && state !== 'unknown' &&
      (state !== 'checking' || entry.localText === undefined);
    entry.check.hidden = state !== 'unknown' && state !== 'checking';
  };
  const registerSubmission = (row, result, detail) => {
    row.dataset.submissionId = detail.dataset.submissionId = result.id;
    const entry = {row, result, detail, localText: result.localText};
    submissionRows.set(result.id, entry);
    paintOutcome(entry);
    return entry;
  };
  const presentSubmission = (result, observed) => {
    let entry = submissionRows.get(result.id);
    if (entry) {
      const previous = entry.result.state;
      // A delayed reservation ACK or snapshot must not undo newer feedback.
      const regresses = inProgress(result.state) && (!inProgress(previous) ||
        previous === 'awaiting_feedback' && result.state === 'pending');
      const changedSinceRequest = observed !== undefined && entry.result !== observed && !inProgress(previous);
      if (previous === 'failed' && !entry.result.local || regresses || changedSinceRequest) return entry.result;
      entry.result = result;
      entry.localText ??= result.localText;
      if (!entry.row.dataset.archiveId) {
        if (result.state === 'sent') {
          // Retain identity for delayed replies and for the canonical row, if it enters the view.
          entry.row.remove(); entry.detached = true;
        } else if (entry.detached) {
          attemptBody.append(entry.row); entry.detached = false;
        }
      }
      paintOutcome(entry);
    } else if (result.state !== 'sent' && (scopedAttempt(pending) && pending.id === result.id ||
        !earlier && !result.archive_id && !result.message)) {
      const row = node('tr'), detail = node('p'), textCell = node('td');
      detail.setAttribute('role', 'status');
      textCell.append(renderText(result.text || '', ''), detail);
      row.append(node('td'), nicknameCell(''), textCell); attemptBody.append(row);
      entry = registerSubmission(row, result, detail);
    }
    return entry?.result || result;
  };
  const recoverAttemptText = attempt => attempt.operation ? attempt.text : recoverText(attempt.text);
  const localOutcome = (attempt, state, detail = '') => {
    if (!scopedAttempt(attempt)) return;
    const payload = attempt.payload ?? attempt.text;
    const text = attempt.operation === 'submission.action' ? '\x01ACTION ' + payload + '\x01' : payload;
    preserveHistory(() => {
      presentSubmission({id: attempt.id, text, state, detail, local: true, localText: recoverAttemptText(attempt)});
    });
  };
  const ownsDraft = (attempt, text, currentRevision) => currentRevision === attempt.revision && text === attempt.text;
  const retainAttempt = attempt => {
    if (!attempt.operation && ownsDraft(attempt, draft.value, revision)) {
      const literal = recoverText(attempt.text);
      if (literal !== draft.value) { draft.value = literal; ++revision; save(); }
    }
    lastAttempt = attempt;
    if (scopedAttempt(attempt)) return;
    const recover = document.getElementById('recover-attempt');
    showDestination(attempt);
    recover.hidden = false;
    recover.onclick = () => recoverDraft(recoverAttemptText(attempt));
  };
  // Older persisted attempts and linked destination drafts still clear on success.
  const clearsDraft = (attempt, text, currentRevision) =>
    !attempt.clearedDraft && attempt.draftCreated !== false && ownsDraft(attempt, text, currentRevision);
  const reconcileLinkedDrafts = (attempt, result) => {
    if (!attempt.source) return;
    const keys = new Set([draftKey(attempt.server, attempt.source.kind, attempt.source.conversation),
      draftKey(attempt.server, attempt.kind, attempt.conversation)]);
    for (const key of keys) {
      if (key === storageKey) continue;
      const saved = JSON.parse(sessionStorage.getItem(key)), linked = saved?.pending;
      // A later send to this destination owns its own binding and draft.
      if (!linked || linked.server !== result.server || linked.conversation !== result.conversation || linked.id !== result.id) continue;
      if (result.state === 'sent') {
        if (clearsDraft(linked, saved.draft, saved.revision)) saved.draft = '';
        saved.lastAttempt = null;
      } else saved.lastAttempt = {...linked, outcome: result.state, detail: result.detail};
      saved.pending = null;
      saved.draft = persistentDraft(saved.draft || '');
      sessionStorage.setItem(key, JSON.stringify(saved));
    }
  };
  const finishAttempt = result => {
    const attempt = pending;
    try { reconcileLinkedDrafts(attempt, result); }
    catch (_) {
      show('The result could not be saved in both views. Check this send again; it will not be replayed.');
      checkSubmission.hidden = false; return;
    }
    if (result.state === 'sent') {
      if (clearsDraft(attempt, draft.value, revision)) draft.value = '';
      lastAttempt = null; document.getElementById('recover-attempt').hidden = true;
    } else {
      retainAttempt({...attempt, outcome: result.state, detail: result.detail});
    }
    pending = null; clearTimeout(lookupTimer); checkSubmission.hidden = true; save(); updateSend();
  };
  const settle = (result, observed) => {
    if (result.server !== form.dataset.server) return;
    if (result.feedback_pending) result = {...result, state: 'awaiting_feedback'};
    if (result.conversation === conversation) {
      const {state, detail} = presentSubmission(result, observed);
      result = {...result, state, detail};
    }
    if (result.conversation !== (pending?.conversation || conversation)) return;
    if (!pending || pending.id !== result.id || posting) return;
    if (inProgress(result.state)) {
      if (pending.conversation !== conversation) checkSubmission.hidden = false;
      return;
    }
    finishAttempt(result);
  };
  draft.addEventListener('input', () => { ++revision; save(); updateSend(); });
  const retryLookup = attempt => {
    if (++lookupRetries < 3) lookupTimer = setTimeout(lookupPending, 1500 * 2 ** (lookupRetries - 1));
    else checkSubmission.hidden = scopedAttempt(attempt);
  };
  const lookupPending = async () => {
    clearTimeout(lookupTimer);
    if (stopped || posting || lookingUp || !pending || !selection) return;
    const attempt = pending, id = attempt.id, generation = selection;
    const observed = submissionRows.get(id)?.result || null;
    lookingUp = true; checkSubmission.hidden = true;
    try {
      const result = await window.SudaLive.request('submission.get', {server: form.dataset.server, conversation: attempt.conversation, id});
      if (stopped || selection !== generation || pending !== attempt) return;
      if (result.server !== form.dataset.server || result.conversation !== attempt.conversation || result.id !== id)
        throw new Error('The saved result did not match this send attempt.');
      preserveHistory(() => settle(result, observed));
      // The source of /msg does not receive the private destination's later send updates.
      if (pending === attempt && !scopedAttempt(attempt) && (result.feedback_pending || inProgress(result.state)))
        retryLookup(attempt);
      else lookupRetries = 0;
    } catch (error) {
      if (!stopped && selection === generation && pending === attempt) {
        if (error.code === 'submission_not_found') {
          // Confirmed absence releases both saved reservations; unavailability below remains uncertain.
          const detail = 'The server has no saved submission. Your text is retained.';
          localOutcome(attempt, 'failed', detail);
          finishAttempt({server: form.dataset.server, conversation: attempt.conversation, id, state: 'failed',
            detail});
        }
        else {
          localOutcome(attempt, 'checking');
          retryLookup(attempt);
        }
      }
    } finally {
      lookingUp = false;
      // A new selection may have arrived while its recovery lookup was still in flight.
      if (!stopped && selection && selection !== generation && pending === attempt)
        lookupTimer = setTimeout(lookupPending, 0);
    }
  };
  checkSubmission.onclick = () => { lookupRetries = 0; lookupPending(); };
  const requestChannelControl = async (operation, arguments_) => {
    if (kind !== 'channel' || stopped || controlPosting || pending || !channelReady())
      throw new Error('This live channel is unavailable. Keep your text.');
    const generation = selection, join = channelControlJoin;
    controlPosting = true; updateSend();
    try {
      const result = await window.SudaLive.request(operation, {server: form.dataset.server, channel, generation, join, ...arguments_});
      const confirmedDeparture = operation === 'channel.kick' && result.state === 'confirmed' && channelControlJoin === null;
      if (stopped || selection !== generation || !confirmedDeparture && channelControlJoin !== join || result.server !== form.dataset.server ||
          result.channel !== channel || result.generation !== generation || result.join !== join) return null;
      return result;
    } finally { controlPosting = false; updateSend(); }
  };
  window.SudaChannelControls = Object.freeze({
    get binding() { return kind === 'channel' && !stopped && channelReady() ? {server: form.dataset.server, channel, generation: selection, join: channelControlJoin} : null; },
    get busy() { return controlPosting || !!pending; },
    get topic() { return knownTopic; },
    request: requestChannelControl
  });
  const destinationLink = document.getElementById('pending-destination');
  const showDestination = peer => {
    destinationLink.hidden = peer.conversation === conversation;
    destinationLink.href = '/history?' + new URLSearchParams({conversation: peer.conversation});
    destinationLink.textContent = 'Open private conversation with ' + peer.target + ' on this server';
  };
  const memberCurrent = binding => {
    const roster = window.SudaRoster?.snapshot;
    return window.SudaRoster?.current && roster &&
      (!Object.hasOwn(binding, 'join') || channelControlJoin === binding.join) &&
      ['server', 'channel', 'generation', 'membership', 'mapping_generation', 'availability_generation'].every(key => roster[key] === binding[key]) &&
      roster.members.some(member => member.member === binding.member && member.nickname === binding.nickname);
  };
  const ensurePeer = async binding => {
    if (stopped || controlPosting || pending || !selectedReady())
      throw new Error('The selected server is unavailable. Keep your text.');
    if (!binding.member && !validNick(binding.nickname)) throw new Error('Enter one valid destination nickname.');
    const generation = selection;
    if (binding.member && (!memberCurrent(binding) || binding.server !== form.dataset.server || binding.channel !== channel || binding.generation !== generation))
      throw new Error('Members changed. Select the current member again.');
    controlPosting = true; updateSend();
    try {
      const params = binding.member ? {channel, membership: binding.membership, member: binding.member} : {nickname: binding.nickname};
      const peer = await window.SudaLive.request('peer.ensure', {server: form.dataset.server, generation, ...params});
      if (stopped || !serverReady || selection !== generation || binding.member && !memberCurrent(binding))
        throw new Error('The selection changed. Open the private conversation again.');
      if (peer.server !== form.dataset.server || peer.kind !== 'peer' || typeof peer.conversation !== 'string' || !/^[1-9][0-9]*$/.test(peer.conversation) || !validNick(peer.target))
        throw new Error('The private destination could not be confirmed. Keep your text.');
      return peer;
    } finally { controlPosting = false; updateSend(); }
  };
  window.SudaPeers = Object.freeze({
    validNickname: validNick,
    get busy() { return stopped || controlPosting || !!pending || !selectedReady(); },
    async open(binding) {
      const peer = await ensurePeer(binding);
      if (save()) window.location.assign('/history?' + new URLSearchParams({conversation: peer.conversation}));
      else throw new Error('The current draft could not be saved. Keep this view open.');
    }
  });
  const queryForm = document.getElementById('peer-query');
  queryForm?.addEventListener('submit', async event => {
    event.preventDefault();
    const status = document.getElementById('peer-query-status'), nickname = queryForm.elements.nickname.value;
    if (!validNick(nickname)) { status.textContent = 'Enter one valid destination nickname.'; return; }
    status.textContent = 'Opening saved private history.';
    try { await window.SudaPeers.open({nickname}); }
    catch (error) { if (!stopped) status.textContent = error.message; }
  });
  const dispatchAttempt = attempt => window.SudaLive.request(attempt.operation,
    {server: attempt.server, conversation: attempt.conversation, id: attempt.id, text: attempt.payload}, () => {
      if (!ownsDraft(attempt, draft.value, revision)) return;
      draft.value = ''; attempt.clearedDraft = true; save();
    });
  // Save the destination before the only send. Opening/reloading either view performs lookup only.
  const bindDestination = (peer, attempt) => {
    if (peer.conversation === conversation) return;
    const key = draftKey(peer.server, peer.kind, peer.conversation);
    const saved = JSON.parse(sessionStorage.getItem(key)) || {draft: '', revision: 0, lastAttempt: null};
    if (saved.pending) throw new Error('This private conversation already has an unresolved send. Open it to check the result.');
    saved.draft = persistentDraft(saved.draft || '');
    saved.pending = {...attempt, text: recoverText(attempt.payload), revision: saved.revision, draftCreated: false};
    sessionStorage.setItem(key, JSON.stringify(saved));
  };
  form.addEventListener('submit', async event => {
    event.preventDefault();
    if (stopped) return;
    const local = matchLocalCommand(draft.value);
    if (local) {
      const submitted = {text: draft.value, revision};
      try {
        local.run(local.argument);
        if (ownsDraft(submitted, draft.value, revision)) {
          draft.value = ''; ++revision; save();
        }
        show('');
      } catch (error) { show(error.message); }
      updateSend();
      return;
    }
    if (controlPosting || joinPosting || (pending && !isJoinCommand(draft.value) && !isWhoisCommand(draft.value))) return;
    let parsed;
    try { parsed = parseComposer(draft.value); }
    catch (error) { show(error.message); return; }
    if (parsed.operation === 'channel.join') {
      const join = node('form');
      join.method = 'post'; join.action = '/join'; join.hidden = true;
      for (const [name, value] of Object.entries({server: form.dataset.server, name: parsed.name,
        csrf: form.elements.csrf.value, mode: 'composer'})) {
        const field = node('input');
        field.type = 'hidden'; field.name = name; field.value = value;
        join.append(field);
      }
      joinPosting = true; updateSend(); save();
      document.body.append(join);
      join.submit();
      return;
    }
    if (parsed.operation === 'members.whois') {
      try {
        if (kind !== 'channel') throw new Error('Use /whois in a channel to look up one of its members.');
        if (!selectedReady()) throw new Error('Wait for the live connection before using /whois.');
        if (!channelReady()) throw new Error('Join this channel and wait for its members before using /whois.');
        const {member} = memberForCommand(parsed.nickname);
        const attempt = {text: draft.value, revision};
        show('');
        await window.SudaWhois(member, draft, message => {
          if (!ownsDraft(attempt, draft.value, revision)) return;
          if (message) { show(message); return; }
          draft.value = ''; ++revision; save(); updateSend();
        });
      } catch (error) { show(error.message); }
      return;
    }
    if (parsed.operation === 'peer.query') {
      const attempt = {text: draft.value, revision};
      try {
        const peer = await ensurePeer({nickname: parsed.nickname});
        showDestination(peer);
        if (revision !== attempt.revision || draft.value !== attempt.text) return;
        draft.value = ''; if (!save()) { draft.value = attempt.text; throw new Error('The draft could not be saved.'); }
        window.location.assign('/history?' + new URLSearchParams({conversation: peer.conversation}));
      } catch (error) { if (!stopped) show(error.message); }
      return;
    }
    if (parsed.operation === 'peer.msg') {
      const source = {text: draft.value, revision};
      let peer;
      try { peer = await ensurePeer({nickname: parsed.nickname}); }
      catch (error) { if (!stopped) show(error.message); return; }
      const bytes = crypto.getRandomValues(new Uint8Array(16));
      const attempt = {...peer, id: Array.from(bytes, b => b.toString(16).padStart(2, '0')).join(''),
        text: source.text, payload: parsed.payload, operation: 'submission.send', revision: source.revision,
        source: {kind, conversation}};
      try {
        pending = attempt;
        if (!save()) throw new Error('The send binding could not be saved. Keep your draft.');
        bindDestination(peer, attempt);
      } catch (error) {
        pending = null; save(); showDestination(peer); show(error.message); return;
      }
      showDestination(peer); posting = true; lookupRetries = 0; updateSend(); show('');
      localOutcome(attempt, 'pending');
      const observed = submissionRows.get(attempt.id)?.result || null;
      try {
        const result = await dispatchAttempt(attempt);
        posting = false;
        if (!stopped && result.id === attempt.id) preserveHistory(() => settle(result, observed));
      } catch (error) { if (!stopped) localOutcome(attempt, 'checking'); }
      finally {
        posting = false;
        if (!stopped) {
          // A newer source edit stays on screen; the explicit link opens its saved destination.
          if (attempt.clearedDraft && revision === source.revision)
            window.location.assign('/history?' + new URLSearchParams({conversation: peer.conversation}));
          lookupPending(); updateSend();
        }
      }
      return;
    }
    if (parsed.operation === 'channel.part') {
      if (kind !== 'channel' || !leaveForm) { show('Use /part in a channel view.'); return; }
      const fields = new URLSearchParams(new FormData(leaveForm));
      const membershipRevision = leaveForm.dataset.membershipRevision;
      if (!hasLeaveMembership(fields.get('channel'))) { show('There is no current channel membership to leave.'); return; }
      if (!membershipRevision) { show('Refresh the channel before leaving.'); return; }
      fields.set('mode', 'composer');
      fields.set('membership_revision', membershipRevision);
      const attempt = {text: draft.value, revision};
      controlPosting = true; updateSend(); show('Saving the channel departure…');
      try {
        const response = await fetch(leaveForm.action, {method: 'POST', body: fields, redirect: 'error', signal: AbortSignal.timeout(10000)});
        // HTTP and WSS can deliver these results in either order.
        if (response.status === 204 || response.status === 409) {
          retiredLeaveRevisions.add(membershipRevision);
          if (leaveForm.dataset.membershipRevision === membershipRevision) delete leaveForm.dataset.membershipRevision;
        }
        if (stopped) return;
        if (response.status === 204) {
          if (revision === attempt.revision && draft.value === attempt.text) draft.value = '';
          show('Channel departure saved.');
        } else if (response.status === 409) show('The saved channel membership has changed. Review the current channel state before leaving.');
        else show('The channel could not be left. Refresh the channel and try again.');
      } catch (_) { if (!stopped) show('Channel departure unconfirmed. Your command will not be replayed.'); }
      finally { controlPosting = false; save(); updateSend(); }
      return;
    }
    if (kind !== 'channel' && (parsed.operation === 'topic.local' || parsed.operation.startsWith('channel.'))) {
      show('This command requires a channel conversation.'); return;
    }
    if (parsed.operation === 'topic.local') {
      show(knownTopic === null ? 'No topic has been received from IRC.' : knownTopic || 'No topic is set.');
      return;
    }
    if (parsed.operation.startsWith('channel.')) {
      const attempt = {text: draft.value, revision};
      try {
        if (parsed.operation === 'channel.kick') {
          const choice = await window.SudaMemberActions.confirmKick(parsed);
          if (!choice) return;
          if (choice.reason !== parsed.reason && revision === attempt.revision && draft.value === attempt.text) {
            draft.value = '/kick ' + parsed.nickname + (choice.reason ? ' ' + choice.reason : '');
            ++revision; attempt.text = draft.value; attempt.revision = revision; save();
          }
          parsed.reason = choice.reason;
        }
        const args = parsed.operation === 'channel.topic' ? {text: parsed.text} : parsed.operation === 'channel.invite' ? {nickname: parsed.nickname} :
          {membership: parsed.membership, member: parsed.member, ...(parsed.operation === 'channel.role' ? {mode: parsed.mode} : {reason: parsed.reason})};
        show('Waiting for IRC confirmation…');
        const result = await requestChannelControl(parsed.operation, args);
        if (!result) return;
        if (result.state === 'confirmed' || result.state === 'unchanged') {
          if (revision === attempt.revision && draft.value === attempt.text) draft.value = '';
          show(result.state === 'unchanged' ? parsed.operation === 'channel.topic' ? 'The topic is already current.' : 'The member already has that role state.' : 'IRC confirmed the channel command.');
        } else show(result.detail || (result.state === 'refused' ? 'IRC refused the channel command. Keep your draft.' :
          result.state === 'busy' ? 'Another IRC command is pending. Keep your draft.' :
          'Channel command unconfirmed. Keep your draft; it will not be replayed.'));
      } catch (error) { if (!stopped) show(error.message); }
      finally { save(); updateSend(); }
      return;
    }
    if (parsed.operation === 'irc.notice') {
      if (noticePosting || !noticeReady()) return;
      const attempt = {text: draft.value, revision, generation: selection};
      let dispatched = false;
      noticePosting = true; updateSend(); show('Writing notice…');
      try {
        const result = await window.SudaLive.request('irc.notice', {server: form.dataset.server, conversation,
          generation: attempt.generation, target: parsed.target, text: parsed.text}, () => { dispatched = true; });
        if (stopped) return;
        if (selection !== attempt.generation || result.state === 'unconfirmed') {
          show('Notice outcome unconfirmed. Your draft is ready for an explicit retry.');
        } else if (!result.history_saved) {
          show('Notice written to IRC. History could not be saved. Delivery is unconfirmed.');
        } else {
          if (revision === attempt.revision && draft.value === attempt.text) draft.value = '';
          show('Notice written to IRC. Delivery is unconfirmed. ');
          const link = node('a', 'Open notice history for ' + parsed.target);
          link.href = '/history?' + new URLSearchParams({conversation: result.destination, message: result.message});
          feedback.append(link);
        }
      } catch (error) {
        if (!stopped) show(error.code ? ({
          unknown_operation: 'This service does not support sending notices.',
          invalid_content: 'The notice target or text was rejected.',
          notice_destination_unavailable: 'The notice destination requires one joined channel.',
          notice_busy: 'The IRC notice queue or protection limit is full.',
          notice_expired: 'The notice expired before it was written.',
          stale_scope: 'The IRC notice selection changed before dispatch.',
          unavailable: 'The IRC connection is unavailable.'
        }[error.code] || 'The notice request was rejected.') : dispatched ?
          'Notice outcome unconfirmed. Your draft is ready for an explicit retry.' : 'Live connection unavailable.');
      } finally { noticePosting = false; save(); updateSend(); }
      return;
    }
    if (parsed.operation.startsWith('irc.')) {
      if (!selectedReady()) return;
      const attempt = {text: draft.value, revision}, generation = selection;
      controlPosting = true; updateSend(); show('Waiting for IRC confirmation…');
      try {
        const result = await window.SudaLive.request(parsed.operation, {server: form.dataset.server, generation, ...(parsed.operation === 'irc.nick' ? {nickname: parsed.nickname} : {reason: parsed.reason})});
        if (stopped || selection !== generation || result.generation !== generation || result.server !== form.dataset.server) return;
        if (result.state === 'confirmed') {
          if (revision === attempt.revision && draft.value === attempt.text) draft.value = '';
          show(parsed.operation === 'irc.away' ? parsed.reason ? 'IRC confirmed away status.' : 'IRC confirmed return from away.' : 'IRC confirmed the command.');
        } else show({refused: 'IRC refused the command.', busy: 'Another IRC command is pending.',
          stale: 'The command scope changed. Keep your draft.', unavailable: 'IRC is unavailable. Keep your draft.',
          unconfirmed: 'Command unconfirmed. Keep your draft; it will not be replayed.'}[result.state] || 'Command unconfirmed.');
      } catch (error) {
        if (!stopped && selection === generation) show(error.code ? error.message : 'Command unconfirmed. Keep your draft; it will not be replayed.');
      } finally { controlPosting = false; save(); updateSend(); }
      return;
    }
    if (!messageReady()) return;
    if (!validSend(parsed.payload, parsed.operation === 'submission.action')) {
      show('Enter one nonempty line within the IRC byte limit, without protocol or CTCP delimiters.'); return;
    }
    const bytes = crypto.getRandomValues(new Uint8Array(16));
    const attempt = {server: form.dataset.server, conversation, kind, target: form.dataset.target, id: Array.from(bytes, b => b.toString(16).padStart(2, '0')).join(''), text: draft.value, payload: parsed.payload, operation: parsed.operation, revision};
    pending = attempt;
    if (!save()) { pending = null; show('The attempt could not be saved in this tab. Keep your draft and retry.'); return; }
    posting = true; lookupRetries = 0; checkSubmission.hidden = true; updateSend(); show('');
    localOutcome(attempt, 'pending');
    const observed = submissionRows.get(attempt.id)?.result || null;
    try {
      const result = await dispatchAttempt(attempt);
      posting = false;
      if (!stopped && result.id === attempt.id) preserveHistory(() => settle(result, observed));
    } catch (error) {
      if (stopped) return;
      if (!error.code || error.code === 'unavailable') localOutcome(attempt, 'checking');
      else {
        localOutcome(attempt, 'failed', error.message);
        finishAttempt({server: attempt.server, conversation, id: attempt.id, state: 'failed', detail: error.message});
      }
    } finally { posting = false; lookupPending(); }
  });
  const node = (tag, text) => { const result = document.createElement(tag); if (text !== undefined) result.textContent = text; return result; };
  const utc = stamp => new Date(Number(stamp)).toISOString().replace('T', ' ').slice(0, 19);
  const decorateRow = row => {
    const cell = row.cells[0];
    if (!cell || !cell.textContent || cell.querySelector('time')) return;
    const full = cell.textContent, time = node('time');
    row.dataset.utcDate = full.slice(0, 10);
    row.classList.toggle('date-start', row.previousElementSibling?.dataset.utcDate !== row.dataset.utcDate);
    time.dateTime = full.replace(' ', 'T') + 'Z'; time.title = full + ' UTC';
    time.setAttribute('aria-label', full + ' UTC');
    time.append(node('span', full.slice(0, 10) + ' \u00b7 UTC'), document.createTextNode(full.slice(11, 16)));
    time.firstElementChild.className = 'message-date'; cell.replaceChildren(time);
  };
  const nicknameLabel = nickname => {
    const name = node('span', nickname); name.className = 'history-nickname'; return name;
  };
  const nicknameCell = nickname => {
    const cell = node('td'); cell.append(nicknameLabel(nickname)); return cell;
  };
  const renderText = (text, sender) => {
    const pre = node('pre');
    const action = text.startsWith('\x01') ? text.slice(1).replace(/\x01$/, '') : null;
    if (action !== null && !action.includes('\x01') && /^ACTION(?: |$)/i.test(action))
      pre.append(node('em', '*' + (sender ? ' ' + sender : '') + action.slice(6)));
    else pre.textContent = text;
    return pre;
  };
  const appendMessage = message => {
    const notice = message.kind === 'notice';
    const entry = submissionRows.get(message.submission);
    const row = entry?.row || node('tr');
    if (notice) row.dataset.entryKind = 'notice';
    row.id = 'message-' + message.id; row.dataset.archiveId = message.id;
    if (entry) {
      entry.detached = false;
      row.cells[0].textContent = utc(message.timestamp);
      row.cells[1].replaceChildren(nicknameLabel(message.sender));
      row.cells[2].querySelector('pre').replaceWith(renderText(message.text, message.sender));
    } else {
      const textCell = node('td');
      if (notice) {
        const label = node('span', message.direction === 'incoming' ? 'Notice · Incoming' : 'Notice · Outgoing');
        label.className = 'notice-label'; textCell.append(label, node('pre', message.text));
      } else textCell.append(renderText(message.text, message.sender));
      row.append(node('td', utc(message.timestamp)), nicknameCell(message.sender), textCell);
    }
    table.tBodies[0].append(row); decorateRow(row);
    if (message.submission) {
      const result = {id: message.submission, state: message.outcome, detail: message.error};
      if (entry) presentSubmission(result);
      else {
        const detail = node('p'); detail.setAttribute('role', 'status'); row.cells[2].append(detail);
        registerSubmission(row, result, detail);
      }
    }
  };
  // The 0.9 templates expose the saved outcome as text. WSS carries the typed state.
  for (const row of [...table.tBodies[0].children, ...attemptBody.children]) {
    if (row.dataset.archiveId) decorateRow(row);
    const id = row.dataset.submissionId;
    if (!id) continue;
    if (submissionRows.has(id)) { row.remove(); continue; }
    const detail = row.querySelector('.submission-detail'), text = detail.textContent;
    const state = text.startsWith('Send failed: ') ? 'failed' : text === unknown ? 'unknown' :
      text === 'Sending…' ? 'pending' : ['Waiting for IRC feedback…', 'Awaiting IRC feedback.'].includes(text) ? 'awaiting_feedback' : 'sent';
    if (!row.dataset.archiveId && state === 'sent') { row.remove(); continue; }
    registerSubmission(row, {id, state, detail: state === 'failed' ? text.slice('Send failed: '.length) : ''}, detail);
  }
  // Saved attempts can repeat an archived submission in the server-rendered data.
  attemptBody.hidden = false;
  refreshEmpty();
  if (following) scrollToEnd();
  const renderGap = gap => {
    let text = gap.reason === 'planned_absence' ? 'Planned absence began: ' + utc(gap.stopped_at) + ' UTC. ' :
      gap.uncertain_start ? 'Last confirmed activity: ' + utc(gap.stopped_at) + ' UTC. The interruption time is unknown. ' :
      'Collection stopped: ' + utc(gap.stopped_at) + ' UTC. ';
    if (gap.reason === 'outage' && gap.left_at) text += 'Deliberate absence requested: ' + utc(gap.left_at) + ' UTC. ';
    text += gap.resumed_at ? 'Resumed: ' + utc(gap.resumed_at) + ' UTC. ' : 'Not yet resumed. ';
    const existing = gaps.get(gap.id), item = existing || node('li'); item.dataset.gapId = gap.id;
    if (existing) existing.firstChild.textContent = text + (gap.after_message === '0' ? 'Before the first archived message.' : '');
    else {
      item.append(document.createTextNode(text));
      if (gap.after_message === '0') item.firstChild.textContent += 'Before the first archived message.';
      else {
        const link = node('a', 'Messages before this ' + (gap.reason === 'planned_absence' ? 'absence' : 'interruption'));
        const query = {conversation};
        if (gap.after_message !== '9223372036854775807') query.before = String(BigInt(gap.after_message) + 1n);
        link.href = '/history?' + new URLSearchParams(query); item.append(link);
      }
      gaps.set(gap.id, item); gapList.append(item);
    }
    document.getElementById('collection-interruptions').hidden = false;
  };
  let received = cursor;
  const applyConversation = result => {
    if (stopped || result.conversation !== conversation || result.kind !== kind || result.server !== form.dataset.server ||
        result.generation !== expectedSelection) return;
    const selected = selection !== result.generation;
    selection = result.generation;
    const followAtApply = followingEnd(), position = followAtApply ? null : capturePosition();
    const state = result.state;
    conversationEpoch = result.position.epoch; transportLost = false;
    membershipState = kind === 'channel' ? state.membership : null;
    const join = state.controls?.available && typeof state.controls.join === 'string' ? state.controls.join : null;
    // A new WSS generation can still snapshot the old IRC join before cleanup finishes.
    // Join tokens are opaque strings; neither generation nor numeric membership IDs renew them.
    retiredChannelJoin = join !== null && retiredChannelJoins.has(join);
    channelControlJoin = retiredChannelJoin ? null : join;
    if (join !== null && !retiredChannelJoin) lastChannelJoin = join;
    knownTopic = kind === 'channel' ? state.topic.text : null;
    if (result.history === 'recent') {
      // A vanished boundary explicitly replaces recent history; an older HTTPS passage stays readable.
      if (!earlier) {
        for (const [id, entry] of submissionRows) if (entry.row.dataset.archiveId) submissionRows.delete(id);
        table.tBodies[0].replaceChildren(); rows.clear();
      }
      received = '0';
      unreadNotices = 0; latestNoticeArrival = null;
      recovering = false; recoveredIncoming = 0;
    }
    if (kind === 'channel' && topic) {
      topic.dataset.state = state.topic.state; topic.dataset.revision = state.topic.revision;
      document.getElementById('topic-status').textContent = state.topic.state === 'current' ? 'Current topic.' :
        state.topic.state === 'last_known' ? 'Last known topic.' : 'Waiting for topic from IRC.';
      const topicText = document.getElementById('topic-text'); topicText.hidden = state.topic.text === null;
      topicText.textContent = state.topic.text === null ? '' : state.topic.text || 'No topic is set.';
      const context = document.getElementById('workspace-topic');
      if (context) {
        context.textContent = topicText.hidden ? document.getElementById('topic-status').textContent : topicText.textContent;
        context.title = document.getElementById('topic-status').textContent + ' ' + context.textContent;
      }
    }
    let arrived = 0;
    for (const message of result.entries) {
      const isNew = compareIds(message.id, received) > 0;
      if (!rows.has(message.id)) {
        if (!earlier) appendMessage(message);
        rows.add(message.id);
        if (isNew && message.direction === 'incoming') {
          if (message.kind === 'notice') { ++unreadNotices; latestNoticeArrival = message.id; }
          else ++arrived;
        }
      }
      if (isNew) received = message.id;
    }
    if (kind === 'channel' && collection) {
      const collectionText = {waiting: 'Waiting to join the channel for the first time.', collecting: 'Collecting messages.',
        interrupted: 'Collection stopped. Waiting to rejoin the channel.', absent: 'Collection is paused by choice.',
        unknown: 'Collection status is unavailable. Check the server logs.'};
      document.getElementById('collection-status').textContent = collectionText[state.collection.state];
      const membership = state.membership;
      const labels = {joined: 'Joined', refused: 'Join refused: ' + membership.reason, leaving: 'Leaving', archived: 'Archived', stopped: 'Server stopped'};
      document.getElementById('membership-status').textContent = labels[membership.state] ||
        (membership.reason ? 'Joining: ' + membership.reason + ' Retrying automatically.' : 'Joining');
      if (leaveForm) {
        leaveForm.hidden = !['joined', 'joining', 'refused', 'stopped'].includes(membership.state);
        const membershipRevision = typeof membership.membership_revision === 'string' ? membership.membership_revision : '';
        if (!retiredLeaveRevisions.has(membershipRevision)) leaveForm.dataset.membershipRevision = membershipRevision;
        leaveForm.querySelector('button').textContent = ['joined', 'stopped'].includes(membership.state) ? 'Leave channel' : 'Cancel join';
      }
    const rejoin = document.getElementById('rejoin-channel'); if (rejoin) rejoin.hidden = membership.state !== 'archived';
    if (result.reset === 'durable_position_unavailable') { gapList.replaceChildren(); gaps.clear(); }
    for (const gap of state.collection.gaps) renderGap(gap);
    }
    available = state.send.available;
    channelFeedback.textContent = state.send.feedback;

    for (const attempt of state.submissions.changes)
      settle({...attempt, server: form.dataset.server, conversation, detail: attempt.error});
    refreshEmpty();
    conversationPosition = {...result.position};
    cursor = result.position.message; table.dataset.cursor = cursor; liveCaughtUp = !result.more;
    unread += arrived;
    if (followAtApply) { following = true; scrollToEnd(); }
    else restorePosition(position);
    // Avoid adding a badge while following a genuinely visible end. Existing badges
    // stay in layout until the read preflight has captured that same visible row.
    if (followAtApply && visibleBoundary()) {
      if (arrivals.hidden) unread = 0;
      if (latestNoticeArrival && rowVisible(document.getElementById('message-' + latestNoticeArrival))) {
        latestNoticeArrival = null; unreadNotices = 0;
      }
    }
    showArrivals(); queueRead(); updateSend();
    if (selected) lookupPending();
    if (recovering) { recoveredIncoming += arrived; recovering = result.more; }
    showLive(result.more ? 'Catching up…' : recoveredIncoming ?
      'Recovered ' + recoveredIncoming + ' incoming message' + (recoveredIncoming === 1 ? '.' : 's.') : 'History is up to date.');
  };
  document.addEventListener('sudagureum:transport', event => {
    showLive(event.detail);
    if (event.detail.startsWith('Session expired')) {
      stoppedReason = event.detail;
      stop();
      const signIn = document.getElementById('session-sign-in');
      if (signIn) signIn.hidden = false;
      commandHelp?.retire(signIn);
    }
  });
  document.addEventListener('sudagureum:disconnected', () => {
    beginRecovery(); transportLost = true;
    if (controlPosting) show('Command unconfirmed. Keep your draft; it will not be replayed.');
    available = false; serverReady = false; selectedServer = null; membershipState = null;
    expectedSelection = selection = channelControlJoin = accountEpoch = conversationEpoch = null;
    updateSend(); liveCaughtUp = false;
    if (pending && pending.conversation !== conversation) showDestination(pending);
    if (pending) localOutcome(pending, 'checking');
  });
  const historyView = 'messages_and_notices';
  const subscribeConversation = () => window.SudaLive.subscribe('conversation', {server: form.dataset.server, conversation, history_view: historyView},
    applyConversation, conversationPosition || {server: form.dataset.server, conversation, epoch: 'https', message: cursor,
      submission: sendRevision, gap: collectionCursor, send: '0', history_view: historyView});
  // The catalog can receive the account snapshot while the history script is still loading.
  if (window.SudaLive.accountSnapshot) applyAccount(window.SudaLive.accountSnapshot);
  subscribeConversation();
  window.addEventListener('online', () => queueRead());
  const resizedReading = () => {
    if (following && !earlier && visibleBoundary()) scrollToEnd();
    reassessReading();
  };
  window.addEventListener('resize', resizedReading);
  document.addEventListener('visibilitychange', reassessReading);
  const readLayout = new ResizeObserver(resizedReading);
  readLayout.observe(log);
  readLayout.observe(table);
  document.addEventListener('sudagureum:visibility', reassessReading);
  // Scroll does not bubble. Capture movement of the viewport and containing scrollers.
  document.addEventListener('scroll', event => {
    if (event.target === document || event.target instanceof Element && event.target.contains(log)) reassessReading();
  }, {capture: true, passive: true});
  window.visualViewport?.addEventListener('scroll', reassessReading, {passive: true});
  window.visualViewport?.addEventListener('resize', resizedReading, {passive: true});
  document.addEventListener('toggle', event => { if (event.target !== commandHelp?.dialog) reassessReading(); }, true);
  queueRead();
  if (pending) {
    if (!scopedAttempt(pending)) { showDestination(pending); checkSubmission.hidden = false; }
    else if (!submissionRows.has(pending.id)) localOutcome(pending, 'checking');
  } else if (lastAttempt) {
    if (scopedAttempt(lastAttempt) && !submissionRows.has(lastAttempt.id))
      localOutcome(lastAttempt, lastAttempt.outcome || 'unknown', lastAttempt.detail);
    retainAttempt(lastAttempt);
  }
  draft.readOnly = false;
})();
// Shared live roster contract for member actions and composer completion.
(() => {
  const panel = document.getElementById('channel-members');
  if (!panel) return;
  const list = document.getElementById('members-list'), status = document.getElementById('members-status');
  const count = document.getElementById('members-count');
  let scope = null, version = 0, snapshot = null, pending = '0', fetching = false, unsupported = false;
  let current = false, retry = null, failures = 0, handled = '0', rosterScope = null, joined = null;
  const compare = (a, b) => a.length - b.length || a.localeCompare(b);
  const matches = data => scope && ['server', 'channel', 'generation'].every(key => data[key] === scope[key]);
  const publish = value => {
    snapshot = value;
    document.dispatchEvent(new CustomEvent('sudagureum:roster', {detail: value}));
  };
  // Actions must require current and revalidate their scope at the server.
  window.SudaRoster = Object.freeze({get snapshot() { return snapshot; }, get current() { return current; }});
  const stale = () => {
    current = false; status.className = ''; status.textContent = 'Updating channel members.';
    for (const button of list.querySelectorAll('.member-whois')) button.disabled = true;
    document.dispatchEvent(new CustomEvent('sudagureum:roster-stale', {detail: {...scope, revision: pending}}));
  };
  const clear = (state = 'unavailable') => {
    current = false;
    const focused = list.contains(document.activeElement);
    list.replaceChildren(); count.textContent = '';
    if (focused) document.getElementById('draft').focus({preventScroll: true});
    panel.dataset.state = state; panel.dataset.membership = '0'; panel.dataset.revision = '0';
    status.className = '';
    status.textContent = state === 'loading' ? 'Loading members.' : 'Live members unavailable.';
    if (snapshot !== null) publish(null);
  };
  const reset = () => {
    ++version; scope = null; rosterScope = null; joined = null; pending = handled = '0'; unsupported = false; failures = 0;
    clearTimeout(retry); retry = null; clear();
  };
  const schedule = delay => { clearTimeout(retry); retry = setTimeout(() => { retry = null; refresh(); }, delay); };
  const refresh = async () => {
    if (fetching || !scope || unsupported) return;
    fetching = true;
    const currentVersion = version, selected = {...scope};
    let failed = false;
    try {
      let page = await window.SudaLive.request('members.open', selected);
      if (currentVersion !== version || !matches(page)) return;
      const first = page, members = [...page.members];
      if (rosterScope && (first.membership !== rosterScope.membership || first.mapping_generation !== rosterScope.mapping_generation || first.availability_generation !== rosterScope.availability_generation) && compare(first.revision, pending) < 0) return;
      rosterScope = {membership: first.membership, mapping_generation: first.mapping_generation, availability_generation: first.availability_generation};
      if (first.state !== 'ready' || (snapshot && (snapshot.membership !== first.membership || snapshot.mapping_generation !== first.mapping_generation || snapshot.availability_generation !== first.availability_generation))) clear(first.state);
      while (page.cursor) {
        page = await window.SudaLive.request('members.page', {...selected, cursor: page.cursor});
        if (currentVersion !== version || !matches(page)) return;
        if (page.membership !== first.membership || page.revision !== first.revision || page.case_mapping !== first.case_mapping || page.mapping_generation !== first.mapping_generation || page.availability_generation !== first.availability_generation)
          throw new Error('Roster changed during paging.');
        members.push(...page.members);
      }
      const fragment = document.createDocumentFragment();
      if (first.state === 'ready') {
        for (let offset = 0; offset < members.length; offset += 128) {
          if (currentVersion !== version) return;
          for (const member of members.slice(offset, offset + 128)) {
            const row = document.createElement('li'); row.className = 'member-row'; row.dataset.nickname = member.nickname; row.dataset.member = member.member;
            const menu = memberMenu(member.nickname);
            colorNickname(menu.firstElementChild);
            memberMenuOptions(menu.lastElementChild, member.nickname);
            const prefix = document.createElement('span'); prefix.className = 'member-prefix';
            prefix.textContent = typeof member.prefix === 'string' ? member.prefix : '';
            row.append(prefix, menu); fragment.append(row);
          }
          await new Promise(resolve => setTimeout(resolve, 0));
        }
      }
      if (currentVersion !== version) return;
      // Publish a complete revision even on a busy channel, then catch up. The
      // visible list remains complete throughout paging and bounded DOM work.
      const focusedMember = list.contains(document.activeElement) ? document.activeElement.closest('.member-row')?.dataset.member : null;
      list.replaceChildren(fragment);
      if (focusedMember) {
        const replacement = Array.from(list.children).find(row => row.dataset.member === focusedMember);
        (replacement?.querySelector('summary') || document.getElementById('draft')).focus({preventScroll: true});
      }
      panel.dataset.state = first.state; panel.dataset.membership = first.membership; panel.dataset.revision = first.revision;
      count.textContent = first.count === null ? '' : '(' + first.count + ')';
      const fresh = compare(pending, first.revision) <= 0;
      status.textContent = first.state === 'ready' ? (!fresh ? 'Updating channel members.' : members.length ? 'Live members.' : 'No live members.') : first.state === 'loading' ? 'Loading members.' : 'Live members unavailable.';
      status.className = first.state === 'ready' && members.length && fresh ? 'visually-hidden' : '';
      handled = first.revision; failures = 0;
      current = first.state === 'ready' && compare(pending, handled) <= 0;
      for (const button of list.querySelectorAll('.member-whois')) button.disabled = !current;
      publish(Object.freeze({...first, cursor: null, members: Object.freeze(members.map(Object.freeze))}));
    } catch (error) {
      if (currentVersion === version) {
        failed = true; stale(); status.textContent = 'Live members could not be refreshed.';
        if (error.code === 'unknown_operation') { unsupported = true; clear(); }
        else if (error.code === 'stale_cursor' || error.code === 'stale_scope') clear();
        // Retry transient failures at most three times. A later notification or
        // socket replacement can resume; failures never spin at zero delay.
        if (!unsupported && ++failures <= 3) schedule(250 * 2 ** (failures - 1));
      }
    } finally {
      fetching = false;
      if (scope && !unsupported && !failed && (currentVersion !== version || compare(pending, handled) > 0)) schedule(50);
    }
  };
  document.addEventListener('sudagureum:conversation-scope', reset);
  document.addEventListener('sudagureum:conversation', event => {
    if (event.detail.kind !== 'channel') return;
    const data = {...event.detail, channel: event.detail.conversation};
    if (!scope || !matches(data)) {
      ++version; scope = {server: data.server, channel: data.channel, generation: data.generation};
      clear('loading'); refresh();
    }
    const isJoined = data.state.membership.state === 'joined';
    if (!isJoined && joined !== false) {
      // Clear immediately, even if a page response from the old membership is held.
      ++version; clear();
    }
    joined = isJoined;
  });
  document.addEventListener('sudagureum:members-changed', event => {
    if (!matches(event.detail) || compare(event.detail.revision, pending) <= 0) return;
    const next = event.detail;
    if (rosterScope && (next.membership !== rosterScope.membership || next.mapping_generation !== rosterScope.mapping_generation || next.availability_generation !== rosterScope.availability_generation)) {
      ++version; clear();
    }
    rosterScope = {membership: next.membership, mapping_generation: next.mapping_generation, availability_generation: next.availability_generation};
    pending = next.revision; failures = 0; stale();
    if (!fetching) schedule(25);
  });
  document.addEventListener('sudagureum:account', event => {
    if (scope && !event.detail.state.servers.some(server => server.key === scope.server && server.connection.state === 'connected')) reset();
  });
  for (const name of ['disconnected', 'resume']) document.addEventListener('sudagureum:' + name, reset);
  document.addEventListener('sudagureum:transport', event => { if (event.detail.startsWith('Session expired')) reset(); });
  window.addEventListener('pagehide', reset);
  document.querySelectorAll('form[action="/logout"]').forEach(form => form.addEventListener('submit', reset));
})();

// Nickname completion shares the synchronized roster and the composer's draft input path.
(() => {
  const form = document.getElementById('composer'), draft = document.getElementById('draft');
  const chooser = document.getElementById('nickname-completion');
  if (!form || !draft || !chooser || form.dataset.kind !== 'channel') return;
  const list = document.getElementById('nickname-options');
  const status = document.getElementById('nickname-completion-status');
  let choice = null, confirmation = null, enterHeld = false, composing = false;
  const close = () => {
    const wasOpen = !chooser.hidden;
    choice = confirmation = null; chooser.hidden = true; list.replaceChildren(); status.textContent = '';
    draft.setAttribute('aria-expanded', 'false'); draft.removeAttribute('aria-activedescendant');
    if (wasOpen) document.dispatchEvent(new CustomEvent('sudagureum:visibility'));
  };
  const roster = () => {
    const source = window.SudaRoster, snapshot = source?.snapshot;
    return source?.current && snapshot?.state === 'ready' && snapshot.server === form.dataset.server &&
      snapshot.channel === form.elements.conversation.value ? snapshot : null;
  };
  const fragment = () => {
    const caret = draft.selectionStart;
    if (caret === null || caret !== draft.selectionEnd) return null;
    // A fragment must end at the caret. Do not complete through an existing nickname suffix.
    if (/^[A-Za-z0-9_\-\[\]\\`^{}|~\p{L}\p{M}\p{N}]/u.test(draft.value.slice(caret))) return null;
    const match = draft.value.slice(0, caret).match(/[A-Za-z0-9_\-\[\]\\`^{}|~\p{L}\p{M}\p{N}]+$/u);
    return match ? {start: caret - match[0].length, end: caret, text: match[0]} : null;
  };
  const unchanged = saved => document.activeElement === draft && draft.value === saved.value &&
    draft.selectionStart === saved.end && draft.selectionEnd === saved.end;
  const valid = saved => !composing && roster() === saved.snapshot && unchanged(saved);
  const invalidate = () => {
    // A roster update can race the Enter intended for a visible choice. Retain
    // that intent without retaining a stale nickname; consume its confirmation.
    const saved = choice || confirmation;
    const keep = saved && !composing && unchanged(saved);
    close();
    if (keep) confirmation = {value: saved.value, end: saved.end};
  };
  const complete = (saved, nickname) => {
    if (!valid(saved) || draft.value.slice(saved.start, saved.end) === nickname) { close(); return; }
    draft.setRangeText(nickname, saved.start, saved.end, 'end');
    close();
    // Reuse revision tracking and sessionStorage persistence; completion never submits the form.
    draft.dispatchEvent(new Event('input', {bubbles: true}));
    draft.focus({preventScroll: true});
  };
  const render = () => {
    // Bound DOM work even when a large channel has thousands of matching nicknames.
    const start = Math.floor(choice.active / 50) * 50, nodes = document.createDocumentFragment();
    for (let index = start; index < Math.min(start + 50, choice.matches.length); ++index) {
      const option = document.createElement('li'); option.id = 'nickname-option-' + index;
      option.setAttribute('role', 'option'); option.setAttribute('aria-selected', String(index === choice.active));
      option.setAttribute('aria-posinset', String(index + 1)); option.setAttribute('aria-setsize', String(choice.matches.length));
      option.dataset.index = String(index); option.textContent = choice.matches[index]; nodes.append(option);
    }
    list.replaceChildren(nodes); chooser.hidden = false; draft.setAttribute('aria-expanded', 'true');
    draft.setAttribute('aria-activedescendant', 'nickname-option-' + choice.active);
    list.querySelector('[aria-selected="true"]').scrollIntoView({block: 'nearest'});
    status.textContent = choice.matches.length + ' nickname matches.';
    document.dispatchEvent(new CustomEvent('sudagureum:visibility'));
  };
  draft.addEventListener('keydown', event => {
    if (event.defaultPrevented || composing || event.isComposing || event.keyCode === 229) return;
    if (event.key === 'Enter' && enterHeld) { event.preventDefault(); return; }
    if (confirmation) {
      if (!unchanged(confirmation)) close();
      else if (event.key === 'Enter') {
        event.preventDefault(); enterHeld = true; close(); return;
      } else {
        if (event.key === 'Escape' || event.key === 'Tab') close();
        // Editing, selection changes and blur clear the intent through their
        // normal events. A modifier key alone must not turn confirmation into send.
        return;
      }
    }
    if (choice) {
      // Tab and Shift+Tab always leave using the browser's ordinary focus order.
      if (event.key === 'Tab') { close(); return; }
      if (event.altKey || event.ctrlKey || event.metaKey || event.shiftKey) { close(); return; }
      if (!valid(choice)) {
        if (event.key === 'Enter') { event.preventDefault(); enterHeld = true; }
        close(); return;
      }
      if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
        event.preventDefault();
        choice.active = (choice.active + (event.key === 'ArrowDown' ? 1 : -1) + choice.matches.length) % choice.matches.length;
        render(); return;
      }
      if (event.key === 'Enter') { event.preventDefault(); enterHeld = true; complete(choice, choice.matches[choice.active]); return; }
      if (event.key === 'Escape') { event.preventDefault(); close(); return; }
      close();
    }
    if (event.key !== 'Tab' || event.shiftKey || event.altKey || event.ctrlKey || event.metaKey) return;
    const snapshot = roster(), part = fragment();
    if (!snapshot || !part) return;
    const prefix = foldIrcNickname(part.text, snapshot.case_mapping);
    const matches = snapshot.members.map(member => member.nickname).filter(nick => foldIrcNickname(nick, snapshot.case_mapping).startsWith(prefix));
    if (!matches.length || (matches.length === 1 && matches[0] === part.text)) return;
    event.preventDefault();
    const saved = {snapshot, value: draft.value, start: part.start, end: part.end, matches, active: 0};
    if (matches.length === 1) complete(saved, matches[0]);
    else { choice = saved; render(); }
  });
  draft.addEventListener('input', close);
  draft.addEventListener('blur', () => { close(); enterHeld = false; });
  draft.addEventListener('click', close);
  draft.addEventListener('compositionstart', () => { composing = true; close(); });
  draft.addEventListener('compositionend', () => { composing = false; });
  document.addEventListener('selectionchange', () => {
    if (choice && !unchanged(choice) || confirmation && !unchanged(confirmation)) close();
  });
  window.addEventListener('keyup', event => { if (event.key === 'Enter') enterHeld = false; });
  window.addEventListener('blur', () => { close(); enterHeld = false; });
  list.addEventListener('pointerdown', event => { if (event.button === 0) event.preventDefault(); });
  list.addEventListener('click', event => {
    const option = event.target.closest('[role="option"]');
    if (choice && option) complete(choice, choice.matches[Number(option.dataset.index)]);
  });
  for (const name of ['roster', 'roster-stale', 'conversation-scope', 'disconnected', 'resume'])
    document.addEventListener('sudagureum:' + name, invalidate);
  form.addEventListener('submit', close);
  window.addEventListener('pagehide', close);
})();

// WHOIS belongs only to this view's current explicit action. Never persist it.
(() => {
  const panel = document.getElementById('member-whois'), list = document.getElementById('members-list');
  if (!panel || !list) return;
  const status = document.getElementById('whois-status'), details = document.getElementById('whois-details');
  const close = document.getElementById('whois-close');
  const chat = close && document.querySelector('.workspace-chat'), home = panel.parentElement;
  let opener = null;
  const visibility = () => document.dispatchEvent(new CustomEvent('sudagureum:visibility'));
  const current = () => {
    const roster = window.SudaRoster, binding = window.SudaChannelControls?.binding;
    return roster?.current && binding &&
      ['server', 'channel', 'generation'].every(key => roster.snapshot?.[key] === binding[key]);
  };
  const updateButtons = () => {
    for (const button of list.querySelectorAll('.member-whois')) button.disabled = !current();
  };
  // Keep one bounded output at the roster's visible edge, without taking focus from Actions.
  const reveal = (member = selected?.member) => {
    if (panel.parentElement !== home) return;
    const scroller = document.getElementById('workspace-roster');
    if (!scroller || panel.hidden || !scroller.getClientRects().length || !panel.getClientRects().length) return;
    const row = Array.from(list.children).find(row => row.dataset.member === member);
    // A late reply or resize must not undo navigation to another member.
    if (!row || !row.contains(document.activeElement)) return;
    const viewport = scroller.getBoundingClientRect(), output = panel.getBoundingClientRect();
    const bounds = row.getBoundingClientRect();
    const top = Math.max(0, viewport.top, output.bottom) + 4, bottom = Math.min(window.innerHeight, viewport.bottom);
    if (bounds.top < top) scroller.scrollTop -= top - bounds.top;
    else if (bounds.bottom > bottom) scroller.scrollTop += bounds.bottom - bottom;
  };
  const keys = ['server', 'channel', 'generation', 'membership', 'mapping_generation', 'availability_generation'];
  let serial = 0, selected = null, pending = false, deadline = null, deferred = null;
  const clear = () => {
    ++serial; selected = null; pending = false; deferred = null; clearTimeout(deadline); deadline = null;
    const visible = !panel.hidden, focused = visible && panel.contains(document.activeElement);
    details.replaceChildren(); status.textContent = ''; panel.hidden = true;
    if (focused) {
      const target = opener?.isConnected && !opener.closest('[hidden], [inert]') ? opener : document.getElementById('history-log');
      target?.focus({preventScroll: true});
    }
    opener = null;
    if (visible && chat) visibility();
  };
  const sameScope = (binding, roster) => {
    const controls = window.SudaChannelControls?.binding;
    return binding && roster?.state === 'ready' && controls && keys.every(key => binding[key] === roster[key]) &&
      ['server', 'channel', 'generation', 'join'].every(key => controls[key] === binding[key]);
  };
  const hasMember = (binding, roster) => sameScope(binding, roster) &&
    roster.members.some(member => member.member === binding.member && member.nickname === binding.nickname);
  const messages = {
    whois_busy: 'Another lookup is still pending. Try again after it finishes.',
    whois_rate_limited: 'Wait a moment before another lookup.',
    whois_startup_overlap: 'An earlier server request for this nickname is still pending.',
    whois_draining: 'A request for this nickname still has unresolved replies.',
    whois_stale: 'This member is no longer current. Select a current member.',
    whois_refused: 'The server could not complete this lookup.',
    whois_not_found: 'This nickname was not found.',
    whois_timeout: 'The lookup timed out.',
    whois_overflow: 'The lookup response exceeded its limit.'
  };
  const retire = () => {
    const onComplete = pending ? selected?.onComplete : null;
    clear();
    onComplete?.(messages.whois_stale);
  };
  const apply = () => {
    const roster = window.SudaRoster?.snapshot;
    if (!hasMember(selected, roster)) { retire(); return; }
    // A complete older snapshot may remain visible while S1 fetches a newer one.
    // Keep the selection/details, but never apply a new private reply until that
    // refresh confirms the same token in the same scope.
    if (!current() || !deferred) { if (current()) reveal(); return; }
    const onComplete = deferred.error ? null : selected.onComplete;
    if (deferred.error) status.textContent = messages[deferred.error] || 'The lookup could not be completed.';
    else {
      const identity = deferred.data.whois;
      status.textContent = 'IRC details for ' + identity.nickname;
      const fragment = document.createDocumentFragment();
      for (const [key, label] of [['nickname', 'Nickname'], ['username', 'Username'], ['hostname', 'Hostname'],
          ['realname', 'Real name'], ['server', 'Server'], ['account', 'Account'], ['away', 'Away']]) {
        if (!Object.hasOwn(identity, key)) continue;
        const term = document.createElement('dt'), value = document.createElement('dd');
        term.textContent = label; value.textContent = identity[key]; fragment.append(term, value);
      }
      details.replaceChildren(fragment);
    }
    deferred = null; pending = false; clearTimeout(deadline); deadline = null; reveal();
    onComplete?.();
  };
  const lookup = async (token, trigger = null, onComplete = null) => {
    const inChat = trigger?.matches('.history-nickname, #draft');
    const destination = inChat ? chat : home;
    const show = text => {
      if (destination && panel.parentElement !== destination)
        destination.insertBefore(panel, inChat ? null : list);
      if (chat) panel.classList.toggle('history-member-whois', inChat);
      if (close) close.hidden = !inChat;
      opener = trigger;
      panel.hidden = false; status.textContent = text;
      if (inChat) {
        panel.scrollTop = 0;
        close.focus({preventScroll: true});
        visibility();
      } else reveal(token);
    };
    const roster = window.SudaRoster?.snapshot;
    // A click is still a new selection while rows are provisional. Retire the
    // previous action before refusing to issue a replacement network request.
    if (!current() || !roster) {
      if (selected && token !== selected.member) {
        clear(); show('Members are updating. Select the member again when ready.');
      }
      return;
    }
    const member = roster.members.find(member => member.member === token);
    if (!member) { clear(); return; }
    if (pending) {
      if (selected?.member !== member.member) { clear(); show(messages.whois_busy); }
      else {
        if (onComplete) selected.onComplete = onComplete;
        if (inChat || trigger && panel.parentElement !== destination) show(status.textContent);
      }
      return;
    }
    clear();
    const action = serial, binding = Object.fromEntries(keys.map(key => [key, roster[key]]));
    binding.member = member.member; binding.nickname = member.nickname; binding.join = window.SudaChannelControls.binding.join;
    selected = {...binding, onComplete}; pending = true; show('Looking up ' + member.nickname + '…');
    deadline = setTimeout(() => {
      if (action !== serial) return;
      ++serial; pending = false; deferred = null; details.replaceChildren(); status.textContent = messages.whois_timeout; reveal();
    }, 8000);
    try {
      const result = await window.SudaLive.request('members.whois', {
        server: binding.server, channel: binding.channel, generation: binding.generation,
        membership: binding.membership, member: binding.member
      });
      if (action !== serial) return;
      if (!['server', 'channel', 'generation', 'membership', 'member'].every(key => result[key] === binding[key])) { retire(); return; }
      deferred = {data: result}; apply();
    } catch (error) {
      if (action !== serial) return;
      if (error.code === 'whois_stale') { retire(); return; }
      deferred = {error: error.code || 'unavailable'}; apply();
    }
  };
  window.SudaWhois = lookup;
  list.addEventListener('click', event => {
    const button = event.target.closest('.member-whois');
    if (!button || !list.contains(button)) return;
    lookup(button.closest('.member-row').dataset.member, button.closest('details')?.querySelector('summary'));
  });
  close?.addEventListener('click', clear);
  if (chat) panel.addEventListener('keydown', event => {
    if (event.key === 'Escape' && panel.parentElement === chat) {
      event.preventDefault(); clear();
    }
  });
  if (typeof ResizeObserver !== 'undefined') new ResizeObserver(() => reveal()).observe(panel);
  window.addEventListener('resize', () => reveal());
  document.addEventListener('sudagureum:visibility', () => reveal());
  for (const event of ['roster', 'channel-controls']) document.addEventListener('sudagureum:' + event, () => {
    updateButtons(); if (selected) apply();
  });
  document.addEventListener('sudagureum:roster-stale', event => {
    updateButtons();
    if (!selected) return;
    const scope = event.detail || {};
    // A provisional notification is not proof of departure. Real scope changes
    // and cleared/unavailable snapshots still invalidate immediately.
    if (['server', 'channel', 'generation', 'membership', 'mapping_generation', 'availability_generation']
        .some(key => scope[key] !== undefined && scope[key] !== selected[key]) ||
        !hasMember(selected, window.SudaRoster?.snapshot)) retire();
  });
  for (const event of ['conversation-scope', 'disconnected', 'resume'])
    document.addEventListener('sudagureum:' + event, retire);
  document.addEventListener('sudagureum:transport', event => { if (event.detail.startsWith('Session expired')) clear(); });
  window.addEventListener('pagehide', clear);
  document.querySelectorAll('form[action="/logout"]').forEach(form => form.addEventListener('submit', clear));
})();

// The account disclosure and its native form also work without JavaScript.
(() => {
  const account = document.getElementById('workspace-account');
  if (!account) return;
  const dismissOutside = event => {
    if (account.open && !account.contains(event.target)) account.open = false;
  };
  account.addEventListener('toggle', () => {
    if (account.open) document.dispatchEvent(new CustomEvent('sudagureum:popup-open', {detail: account}));
  });
  document.addEventListener('sudagureum:popup-open', event => {
    if (event.detail !== account) account.open = false;
  });
  document.addEventListener('pointerdown', dismissOutside);
  document.addEventListener('focusin', dismissOutside);
  document.addEventListener('keydown', event => {
    if (event.key !== 'Escape' || event.defaultPrevented || !account.open || !account.contains(event.target)) return;
    event.preventDefault();
    event.stopImmediatePropagation();
    account.open = false;
    account.querySelector('summary').focus();
  }, true);
})();

// Topic editing uses the same live-join dispatcher as composer channel commands.
(() => {
  const edit = document.getElementById('topic-edit'), form = document.getElementById('topic-editor');
  if (!edit || !form || !window.SudaChannelControls) return;
  const input = document.getElementById('topic-draft'), status = document.getElementById('topic-feedback');
  const save = document.getElementById('topic-save'), clear = document.getElementById('topic-clear'), cancel = document.getElementById('topic-cancel');
  let binding = null, revision = 0, dirty = false;
  const same = (a, b) => a && b && ['server', 'channel', 'generation', 'join'].every(key => a[key] === b[key]);
  const close = () => { form.hidden = true; binding = null; dirty = false; };
  const update = () => {
    const controls = window.SudaChannelControls, current = controls.binding;
    edit.disabled = !current || controls.busy;
    save.disabled = clear.disabled = !current || controls.busy;
    cancel.disabled = controls.busy;
    if (!form.hidden && !same(binding, current)) {
      binding = current;
      status.textContent = current ? 'The live channel changed. Review your text and save again.' :
        'Live connection unavailable. Your topic text remains editable.';
    }
  };
  edit.addEventListener('click', () => {
    const current = window.SudaChannelControls.binding;
    if (!current || window.SudaChannelControls.busy) return;
    binding = current; ++revision;
    if (form.hidden && !dirty) input.value = window.SudaChannelControls.topic ?? '';
    form.hidden = false; status.textContent = ''; input.focus(); update();
  });
  input.addEventListener('input', () => { ++revision; dirty = true; });
  cancel.addEventListener('click', close);
  const submit = async text => {
    if (!same(binding, window.SudaChannelControls.binding) || window.SudaChannelControls.busy) return;
    const selected = binding, submittedRevision = revision;
    status.textContent = 'Waiting for IRC topic confirmation…';
    try {
      const result = await window.SudaChannelControls.request('channel.topic', {text});
      if (!result || !same(selected, window.SudaChannelControls.binding)) return;
      if (result.state === 'confirmed' || result.state === 'unchanged') {
        status.textContent = result.state === 'unchanged' ? 'The topic is already current.' : 'IRC confirmed the topic.';
        if (revision === submittedRevision && input.value === text) close();
      } else status.textContent = result.detail || (result.state === 'refused' ? 'IRC refused the topic. Your text remains editable.' :
        'Topic unconfirmed. Your text remains editable; it will not be replayed.');
    } catch (error) {
      if (same(selected, window.SudaChannelControls.binding)) status.textContent = error.code ? error.message :
        'Topic unconfirmed. Your text remains editable; it will not be replayed.';
    } finally { update(); }
  };
  form.addEventListener('submit', event => { event.preventDefault(); submit(input.value); });
  clear.addEventListener('click', () => { input.value = ''; ++revision; dirty = true; submit(''); });
  for (const name of ['channel-controls', 'disconnected', 'conversation-scope'])
    document.addEventListener('sudagureum:' + name, update);
  window.addEventListener('pagehide', close);
  update();
})();

// Member roles share roster identity with WHOIS without owning its lookup state.
(() => {
  const list = document.getElementById('members-list'), status = document.getElementById('channel-control-status');
  if (!list || !status || !window.SudaChannelControls) return;
  const snapshot = () => {
    const scope = window.SudaChannelControls.binding, roster = window.SudaRoster?.snapshot;
    return scope && window.SudaRoster?.current && roster?.state === 'ready' &&
      ['server', 'channel', 'generation'].every(key => scope[key] === roster[key]) ? roster : null;
  };
  const keys = ['server', 'channel', 'generation', 'membership', 'mapping_generation', 'availability_generation'];
  const capture = (roster, member) => member && {
    ...Object.fromEntries(keys.map(key => [key, roster[key]])), join: window.SudaChannelControls.binding.join,
    member: member.member, nickname: member.nickname
  };
  const target = row => {
    const roster = snapshot();
    return capture(roster, roster?.members.find(member => member.member === row.dataset.member));
  };
  const forNickname = nickname => {
    const roster = snapshot();
    if (!roster) return null;
    const key = value => foldIrcNickname(value, roster.case_mapping);
    const matches = roster.members.filter(member => key(member.nickname) === key(nickname));
    return matches.length === 1 ? capture(roster, matches[0]) : null;
  };
  const current = selected => {
    const roster = snapshot();
    return roster && selected.membership === roster.membership &&
      (!Object.hasOwn(selected, 'join') || selected.join === window.SudaChannelControls.binding.join &&
        keys.every(key => selected[key] === roster[key])) &&
      roster.members.some(member => member.member === selected.member && member.nickname === selected.nickname);
  };
  const canModerate = action => {
    const roster = snapshot();
    return roster && !window.SudaChannelControls.busy &&
      (action === 'kick' || roster.role_modes?.includes(action[1]));
  };
  const update = () => {
    for (const button of list.querySelectorAll('[data-channel-action]'))
      button.disabled = !canModerate(button.dataset.channelAction);
  };
  const role = async (selected, mode) => {
    const binding = window.SudaChannelControls.binding;
    if (!current(selected) || !canModerate(mode)) return;
    status.textContent = 'Waiting for IRC confirmation…';
    try {
      const result = await window.SudaChannelControls.request('channel.role',
        {membership: selected.membership, member: selected.member, mode});
      if (!result || !window.SudaChannelControls.binding || binding.join !== window.SudaChannelControls.binding.join) return;
      status.textContent = result.state === 'unchanged' ? 'The member already has that role state.' : result.state === 'confirmed' ? 'IRC confirmed ' + mode + ' for ' + selected.nickname + '.' :
        result.state === 'refused' ? 'IRC refused the role change.' : 'Role change unconfirmed. It will not be replayed.';
    } catch (error) { status.textContent = error.code ? error.message : 'Role change unconfirmed. It will not be replayed.'; }
  };
  window.SudaMemberActions = Object.freeze({target, forNickname, current, canModerate, role});
  list.addEventListener('click', event => {
    const button = event.target.closest('[data-channel-action]');
    if (!button || button.disabled || !/^[+-][vo]$/.test(button.dataset.channelAction)) return;
    const selected = target(button.closest('.member-row'));
    if (selected) role(selected, button.dataset.channelAction);
  });
  for (const name of ['channel-controls', 'roster', 'roster-stale', 'conversation-scope', 'disconnected'])
    document.addEventListener('sudagureum:' + name, update);
  update();
})();

// Inviting requires a live channel join, independently of roster availability.
(() => {
  const form = document.getElementById('channel-invite');
  if (!form || !window.SudaChannelControls) return;
  const input = document.getElementById('invite-nickname'), button = document.getElementById('invite-send');
  const status = document.getElementById('channel-control-status');
  let revision = 0, waiting = null;
  const same = (a, b) => a && b && ['server', 'channel', 'generation', 'join'].every(key => a[key] === b[key]);
  const update = () => {
    const controls = window.SudaChannelControls;
    button.disabled = !controls.binding || controls.busy;
    if (waiting && !same(waiting, controls.binding))
      status.textContent = 'Invite unconfirmed. Your nickname remains editable; it will not be replayed.';
  };
  input.addEventListener('input', () => { ++revision; });
  form.addEventListener('submit', async event => {
    event.preventDefault(); if (button.disabled) return;
    const nickname = input.value, submitted = revision, binding = window.SudaChannelControls.binding;
    waiting = binding; status.textContent = 'Waiting for IRC invite confirmation…';
    try {
      const result = await window.SudaChannelControls.request('channel.invite', {nickname});
      if (!result || !same(binding, window.SudaChannelControls.binding)) return;
      if (result.state === 'confirmed') {
        status.textContent = 'IRC confirmed the invite of ' + nickname + '.';
        if (revision === submitted && input.value === nickname) input.value = '';
      } else status.textContent = result.state === 'refused' ? 'IRC refused the invite. Your nickname remains editable.' :
        'Invite unconfirmed. Your nickname remains editable; it will not be replayed.';
    } catch (error) {
      if (same(binding, window.SudaChannelControls.binding)) status.textContent = error.code ? error.message :
        'Invite unconfirmed. Your nickname remains editable; it will not be replayed.';
    } finally { waiting = null; update(); }
  });
  for (const name of ['channel-controls', 'conversation-scope', 'disconnected'])
    document.addEventListener('sudagureum:' + name, update);
  update();
})();

// A kick is confirmed against the exact live join and member selected by the user.
(() => {
  const dialog = document.getElementById('kick-confirm'), actions = window.SudaMemberActions;
  if (!dialog || !actions) return;
  const input = document.getElementById('kick-reason'), submit = document.getElementById('kick-submit');
  const status = document.getElementById('channel-control-status');
  let pending = null, retained = null;
  const same = (a, b) => a && b && ['server', 'channel', 'generation', 'join'].every(key => a[key] === b[key]);
  const key = (binding, target) => JSON.stringify([binding.server, binding.channel, binding.join, target.membership, target.member]);
  const finish = choice => {
    if (!pending) return;
    const selected = pending; pending = null;
    retained = {key: key(selected.binding, selected.target), reason: input.value};
    if (dialog.open) dialog.close();
    const opener = selected.opener?.isConnected && !selected.opener.closest('[hidden], [inert]') ? selected.opener : document.getElementById('draft');
    opener?.focus({preventScroll: true});
    selected.resolve(choice);
  };
  const update = () => {
    if (pending && (!same(pending.binding, window.SudaChannelControls.binding) || !actions.current(pending.target))) {
      status.textContent = 'The selected member or live channel changed. Review the current member before trying again.';
      finish(null);
    }
  };
  const confirmKick = target => {
    const binding = window.SudaChannelControls.binding;
    if (pending || !binding || window.SudaChannelControls.busy || !actions.current(target))
      return Promise.reject(new Error('This member is no longer current. Review the live roster.'));
    return new Promise(resolve => {
      pending = {binding, target, resolve, opener: document.activeElement};
      document.getElementById('kick-feedback').textContent = '';
      input.value = Object.hasOwn(target, 'reason') ? target.reason : retained?.key === key(binding, target) ? retained.reason : '';
      document.getElementById('kick-target').textContent = 'Kick ' + target.nickname + ' from ' + document.getElementById('composer').dataset.target + '?';
      submit.textContent = 'Kick ' + target.nickname;
      dialog.showModal(); input.focus();
    });
  };
  submit.addEventListener('click', () => {
    update(); if (!pending) return;
    if (/[\x00\r\n\x01]/.test(input.value)) {
      document.getElementById('kick-feedback').textContent = 'Enter one reason without protocol or CTCP delimiters.';
      input.focus(); return;
    }
    finish({reason: input.value});
  });
  document.getElementById('kick-cancel').addEventListener('click', () => finish(null));
  dialog.addEventListener('cancel', event => { event.preventDefault(); finish(null); });
  dialog.addEventListener('close', () => { if (!dialog.open) finish(null); });
  const kick = async selected => {
    if (!actions.current(selected) || !actions.canModerate('kick')) return;
    try {
      const choice = await confirmKick(selected);
      if (!choice) return;
      if (!actions.current(selected)) throw new Error('This member is no longer current. Review the live roster.');
      status.textContent = 'Waiting for IRC kick confirmation…';
      const result = await window.SudaChannelControls.request('channel.kick',
        {membership: selected.membership, member: selected.member, reason: choice.reason});
      if (!result) return;
      status.textContent = result.state === 'confirmed' ? 'IRC confirmed the kick of ' + selected.nickname + '.' :
        result.state === 'refused' ? 'IRC refused the kick. The reason is retained for this member.' :
        'Kick unconfirmed. The reason is retained; it will not be replayed.';
    } catch (error) { status.textContent = error.message || 'Kick unconfirmed. It will not be replayed.'; }
  };
  window.SudaMemberActions = Object.freeze({...actions, confirmKick, kick});
  document.getElementById('members-list').addEventListener('click', event => {
    const button = event.target.closest('[data-channel-action="kick"]');
    if (!button || button.disabled) return;
    const selected = actions.target(button.closest('.member-row'));
    if (selected) kick(selected);
  });
  for (const name of ['channel-controls', 'roster', 'roster-stale', 'conversation-scope', 'disconnected'])
    document.addEventListener('sudagureum:' + name, update);
  window.addEventListener('pagehide', () => finish(null));
})();

// Message is an explicit roster action. Provisional or replaced rows cannot open a peer.
(() => {
  const list = document.getElementById('members-list');
  if (!list || !window.SudaPeers) return;
  const refresh = () => {
    for (const button of list.querySelectorAll('.member-message'))
      button.disabled = !window.SudaRoster?.current || window.SudaPeers?.busy !== false;
  };
  list.addEventListener('click', async event => {
    const button = event.target.closest('.member-message');
    if (!button || button.disabled) return;
    const roster = window.SudaRoster?.snapshot, row = button.closest('.member-row');
    const member = roster?.members.find(member => member.member === row.dataset.member && member.nickname === row.dataset.nickname);
    if (!window.SudaRoster?.current || !member) return;
    const binding = {...roster, member: member.member, nickname: member.nickname};
    try { await window.SudaPeers.open(binding); }
    catch (error) { document.getElementById('send-status').textContent = error.message; }
    finally { refresh(); }
  });
  for (const name of ['roster', 'roster-stale', 'channel-controls', 'conversation-scope', 'disconnected'])
    document.addEventListener('sudagureum:' + name, refresh);
})();

// The archive records a nickname, so a history menu addresses its current holder.
(() => {
  const table = document.getElementById('history-messages'), form = document.getElementById('composer');
  if (!table || !form) return;
  const log = document.getElementById('history-log');
  const draft = document.getElementById('draft');
  const actions = window.SudaMemberActions;
  const peers = window.SudaPeers;
  let open = null;

  const visible = trigger => trigger.isConnected && !trigger.closest('[inert], [hidden]') &&
    trigger.getClientRects().length;
  const visibility = () => document.dispatchEvent(new CustomEvent('sudagureum:visibility'));
  const dismiss = (returnFocus = false) => {
    if (!open) return;
    const {menu, trigger} = open;
    open = null;
    if (returnFocus && visible(trigger)) trigger.focus({preventScroll: true});
    menu.open = false; trigger.setAttribute('aria-expanded', 'false');
    if (trigger.matches('.history-nickname')) menu.lastElementChild.replaceChildren();
    visibility();
  };
  const containsFocus = () => open?.menu.contains(document.activeElement);
  const enabled = () => [...open.menu.querySelectorAll('[role="menuitem"]:enabled')];
  const focusOption = button => {
    button?.focus({preventScroll: true});
    if (!button) return;
    const options = open.menu.lastElementChild;
    const pane = options.getBoundingClientRect(), row = button.getBoundingClientRect();
    if (row.bottom > pane.bottom) options.scrollTop += row.bottom - pane.bottom;
    else if (row.top < pane.top) options.scrollTop += row.top - pane.top;
  };
  const positionHistoryMenu = () => {
    if (!open?.history) return;
    const {menu, trigger} = open, box = menu.lastElementChild;
    const anchor = trigger.getBoundingClientRect(), logRect = log.getBoundingClientRect();
    const viewport = window.visualViewport, margin = 8;
    const left = (viewport?.offsetLeft ?? 0) + margin, top = (viewport?.offsetTop ?? 0) + margin;
    const right = left + (viewport?.width ?? document.documentElement.clientWidth) - 2 * margin;
    const bottom = top + (viewport?.height ?? document.documentElement.clientHeight) - 2 * margin;
    if (right <= left || bottom <= top || anchor.bottom <= Math.max(top, logRect.top) ||
        anchor.top >= Math.min(bottom, logRect.bottom) || anchor.right <= left || anchor.left >= right) {
      dismiss(containsFocus());
      return;
    }
    box.style.maxWidth = right - left + 'px';
    box.style.maxHeight = bottom - top + 'px';
    const {width, height} = box.getBoundingClientRect();
    const below = anchor.bottom + 4, above = anchor.top - height - 4;
    const logTop = Math.max(top, logRect.top + log.clientTop);
    const logBottom = Math.min(bottom, logRect.top + log.clientTop + log.clientHeight);
    const y = below + height <= logBottom || above < logTop && below + height <= bottom ? below : above;
    box.style.left = Math.max(left, Math.min(anchor.left, right - width)) + 'px';
    box.style.top = Math.max(top, Math.min(y, bottom - height)) + 'px';
  };
  const canMessage = (nickname, kind) => {
    if (peers.busy) return false;
    if (kind !== 'address' || !actions) return true;
    const controls = window.SudaChannelControls;
    return (!controls.binding || window.SudaRoster?.current) && !actions.forNickname(nickname);
  };
  const refresh = () => {
    if (!open) return;
    const {menu, trigger, history, target, kind, nickname} = open;
    if (!visible(trigger) || (target && !actions.current(target)) ||
        (history && kind === 'address' && actions?.forNickname(nickname))) {
      dismiss(containsFocus());
      return;
    }
    if (!history) return;
    for (const button of menu.querySelectorAll('[role="menuitem"]')) {
      if (button.matches('.member-reply')) button.disabled = false;
      else if (button.matches('.member-message')) button.disabled = !canMessage(nickname, kind);
      else if (button.matches('.member-whois')) button.disabled = !target;
      else button.disabled = !target || !actions.canModerate(button.dataset.channelAction);
    }
  };
  const show = (menu, edge) => {
    dismiss();
    const trigger = menu.firstElementChild, history = trigger.matches('.history-nickname');
    const nickname = trigger.textContent;
    const target = history ? actions?.forNickname(nickname) : actions?.target(menu.closest('.member-row'));
    const kind = target ? 'current' : form.dataset.kind === 'peer' && nickname === form.dataset.target ? 'reply' : 'address';
    open = {menu, trigger, history, nickname, target, kind};
    if (history) {
      const address = target?.nickname ?? nickname, options = menu.lastElementChild;
      options.setAttribute('aria-label', 'Actions for ' + address);
      memberMenuOptions(options, address, kind);
    }
    menu.open = true; trigger.setAttribute('aria-expanded', 'true');
    refresh(); positionHistoryMenu();
    if (!open) return;
    document.dispatchEvent(new CustomEvent('sudagureum:popup-open', {detail: menu}));
    visibility();
    const buttons = enabled();
    focusOption(edge === 'last' ? buttons.at(-1) : buttons[0]);
  };

  document.addEventListener('click', event => {
    const trigger = event.target.closest('.member-menu > summary');
    if (trigger) {
      event.preventDefault();
      const menu = trigger.parentElement;
      if (open?.menu === menu) dismiss(true);
      else show(menu, 'first');
      return;
    }
    const button = event.target.closest('.member-menu [role="menuitem"]');
    if (!open || !button || button.disabled || !open.menu.contains(button)) return;
    const {history, target, trigger: opener, nickname, kind} = open;
    const action = button.dataset.channelAction;
    dismiss(true);
    if (!history) return; // The roster's existing handlers still receive this click.
    if (target && !actions.current(target) || button.matches('.member-message') && !canMessage(nickname, kind)) return;
    if (button.matches('.member-reply')) draft.focus({preventScroll: true});
    else if (button.matches('.member-whois')) window.SudaWhois(target.member, opener);
    else if (action === 'kick') actions.kick(target);
    else if (action) actions.role(target, action);
    else if (button.matches('.member-message')) {
      peers.open(target ?? {nickname}).catch(error => {
        document.getElementById('send-status').textContent = error.message;
      });
    }
  }, true);
  document.addEventListener('keydown', event => {
    const menu = event.target.closest('.member-menu');
    if (event.key === 'Escape' && open) {
      event.preventDefault(); dismiss(true);
      return;
    }
    if (event.key === 'Tab' && open && !event.altKey && !event.ctrlKey && !event.metaKey) {
      dismiss(containsFocus());
      return;
    }
    if (!menu || !['ArrowUp', 'ArrowDown', 'Home', 'End'].includes(event.key)) return;
    event.preventDefault();
    const last = event.key === 'ArrowUp' || event.key === 'End';
    if (open?.menu !== menu) { show(menu, last ? 'last' : 'first'); return; }
    const buttons = enabled(), index = buttons.indexOf(event.target);
    if (!buttons.length) return;
    const next = index < 0 ? (last ? buttons.length - 1 : 0) :
      (index + (last ? -1 : 1) + buttons.length) % buttons.length;
    focusOption(buttons[event.key === 'Home' ? 0 : event.key === 'End' ? buttons.length - 1 : next]);
  }, true);
  document.addEventListener('focusin', event => {
    if (open && !open.menu.contains(event.target)) dismiss();
  });
  document.addEventListener('pointerdown', event => {
    if (open && !open.menu.contains(event.target)) dismiss();
  });
  document.addEventListener('sudagureum:popup-open', event => {
    if (open && open.menu !== event.detail) dismiss();
  });
  document.addEventListener('sudagureum:visibility', () => {
    if (open && !visible(open.trigger)) dismiss();
  });
  const resize = () => dismiss(containsFocus());
  window.addEventListener('resize', resize);
  window.visualViewport?.addEventListener('resize', resize);
  window.visualViewport?.addEventListener('scroll', positionHistoryMenu, {passive: true});
  log.addEventListener('scroll', positionHistoryMenu, {passive: true});
  for (const name of ['roster', 'roster-stale', 'channel-controls'])
    document.addEventListener('sudagureum:' + name, refresh);
  for (const name of ['conversation-scope', 'disconnected', 'resume'])
    document.addEventListener('sudagureum:' + name, resize);
  window.addEventListener('pagehide', () => dismiss());
})();

// Enhance the server-rendered workspace only when native focus isolation is available.
(() => {
  const root = document.getElementById('history-workspace');
  const navigation = document.getElementById('workspace-navigation');
  const main = document.getElementById('workspace-main');
  const header = main?.querySelector('header');
  const roster = document.getElementById('workspace-roster');
  const log = document.getElementById('history-log');
  const form = document.getElementById('composer');
  if (!root || !navigation || !header || !log || !form || !('inert' in HTMLElement.prototype)) return;
  const draft = document.getElementById('draft');
  const membersHeading = document.getElementById('members-heading');
  const membersStatus = document.getElementById('members-status');
  const membersStatusHome = membersStatus?.parentElement;
  const small = matchMedia('(max-width:760px)');
  const button = (id, label, target) => {
    const node = document.createElement('button');
    node.id = id; node.type = 'button'; node.textContent = label;
    node.setAttribute('aria-label', label);
    if (target) { node.setAttribute('aria-controls', target.id); node.setAttribute('aria-expanded', 'false'); }
    return node;
  };
  const navToggle = button('workspace-nav-toggle', 'Conversations', navigation);
  const membersToggle = button('workspace-members-toggle', 'Members', roster);
  const decorate = (control, shapes) => {
    const icon = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
    icon.setAttribute('viewBox', '0 0 20 20'); icon.setAttribute('aria-hidden', 'true');
    for (const [tag, attributes] of shapes) {
      const shape = document.createElementNS(icon.namespaceURI, tag);
      for (const [name, value] of Object.entries(attributes)) shape.setAttribute(name, value);
      icon.append(shape);
    }
    const label = document.createElement('span'); label.className = 'workspace-control-label';
    label.textContent = control.textContent; control.title = control.textContent;
    control.className = 'workspace-toolbar-control'; control.replaceChildren(icon, label);
  };
  decorate(navToggle, [['path', {d: 'M3 5h14M3 10h14M3 15h14'}]]);
  decorate(membersToggle, [['circle', {cx: '8', cy: '6', r: '2.8'}],
    ['path', {d: 'M2 16c.5-5.9 11.5-5.9 12 0M13 3.8a2.5 2.5 0 0 1 0 4.8m1.4 2.8q3.2.7 3.6 4.6'}]]);
  const details = document.getElementById('workspace-details');
  const account = document.getElementById('workspace-account');
  header.prepend(navToggle);
  if (roster) header.insertBefore(membersToggle, details);
  const backdrop = button('workspace-backdrop', 'Close panel');
  backdrop.tabIndex = -1; backdrop.hidden = true;
  document.body.append(backdrop);
  const panels = [navigation, roster].filter(Boolean);
  for (const panel of panels) {
    const close = button(panel.id + '-close', panel === navigation ? 'Close conversations' : 'Close members');
    close.className = 'workspace-drawer-close'; panel.prepend(close);
    close.addEventListener('click', () => closeDrawer());
  }
  let drawer = null, opener = null, position = null, desktopMembers = true, desktopMembersRequested = false;
  const isolation = new Map();
  const originalRoles = new Map(panels.map(panel => [panel, panel.getAttribute('role')]));
  const visible = node => {
    if (!node?.isConnected || node.closest('[inert], [hidden]') || !node.getClientRects().length ||
        getComputedStyle(node).visibility === 'hidden') return false;
    for (let parent = node.parentElement; parent; parent = parent.parentElement)
      if (parent.tagName === 'DETAILS' && !parent.open && !parent.querySelector('summary')?.contains(node)) return false;
    return true;
  };
  const focusable = panel => [...panel.querySelectorAll('a[href], button, input, select, textarea, summary, [tabindex]')]
    .filter(node => !node.disabled && node.tabIndex >= 0 && visible(node));
  const drawerViewport = () => {
    const view = window.visualViewport;
    return {top: view?.offsetTop || 0, left: view?.offsetLeft || 0,
      bottom: Math.min(innerHeight, view ? view.offsetTop + view.height : innerHeight),
      right: Math.min(innerWidth, view ? view.offsetLeft + view.width : innerWidth)};
  };
  const sizeDrawer = () => {
    if (!drawer) return;
    const view = drawerViewport();
    for (const [key, value] of Object.entries({top: view.top, left: view.left,
      height: view.bottom - view.top, width: view.right - view.left}))
      root.style.setProperty('--workspace-view-' + key, value + 'px');
  };
  const revealFocus = (node, container = drawer) => {
    if (!container?.contains(node)) return;
    // Reveal only within the active panel, never by scrolling its background.
    for (let parent = node.parentElement; parent && container.contains(parent); parent = parent.parentElement) {
      const style = getComputedStyle(parent);
      if (parent !== container && !/(auto|scroll)/.test(style.overflowX + style.overflowY)) continue;
      const area = drawerViewport();
      for (let clip = parent; clip && container.contains(clip); clip = clip.parentElement) {
        const css = getComputedStyle(clip), bounds = clip.getBoundingClientRect();
        const top = bounds.top + clip.clientTop, left = bounds.left + clip.clientLeft;
        if (clip === container || /(auto|scroll|hidden|clip|overlay)/.test(css.overflowY)) {
          area.top = Math.max(area.top, top); area.bottom = Math.min(area.bottom, top + clip.clientHeight);
        }
        if (clip === container || /(auto|scroll|hidden|clip|overlay)/.test(css.overflowX)) {
          area.left = Math.max(area.left, left); area.right = Math.min(area.right, left + clip.clientWidth);
        }
      }
      const whois = document.getElementById('member-whois');
      if (parent === roster && document.getElementById('members-list')?.contains(node) && whois && !whois.hidden &&
          getComputedStyle(whois).position === 'sticky') {
        const panel = whois.getBoundingClientRect();
        if (panel.top < area.bottom && panel.bottom > area.top) area.top = Math.max(area.top, panel.bottom);
      }
      const target = node.getBoundingClientRect();
      if (target.bottom > area.bottom) parent.scrollTop += target.bottom - area.bottom;
      else if (target.top < area.top) parent.scrollTop += target.top - area.top;
      if (target.right > area.right) parent.scrollLeft += target.right - area.right;
      else if (target.left < area.left) parent.scrollLeft += target.left - area.left;
    }
  };
  const focus = node => {
    if (!visible(node) || node.disabled) return false;
    node.focus({preventScroll: true}); revealFocus(node);
    return document.activeElement === node;
  };
  const fallbackFocus = () => focus(navToggle) || focus(membersToggle) || focus(log);
  const notify = () => document.dispatchEvent(new CustomEvent('sudagureum:visibility'));
  const eligible = () => {
    const snapshot = window.SudaRoster?.snapshot;
    // A retained ready snapshot remains inspectable while actions wait for its next revision.
    return Boolean(roster && snapshot?.state === 'ready' && form.dataset.kind === 'channel' &&
      snapshot.server === form.dataset.server && snapshot.channel === form.elements.conversation.value);
  };
  const capture = () => {
    const edge = log.getBoundingClientRect().top;
    const row = [...log.querySelectorAll('tbody tr[id]')].find(node => node.getBoundingClientRect().bottom > edge);
    return {row, offset: row ? row.getBoundingClientRect().top - edge : 0, top: log.scrollTop, left: log.scrollLeft};
  };
  const restore = saved => {
    if (!saved) return;
    if (saved.row?.isConnected) log.scrollTop += saved.row.getBoundingClientRect().top - log.getBoundingClientRect().top - saved.offset;
    else log.scrollTop = saved.top;
    log.scrollLeft = saved.left;
  };
  const release = () => { for (const [node, inert] of isolation) node.inert = inert; isolation.clear(); };
  const isolate = panel => {
    // Walk the active branch so nested roster markup and all body siblings remain isolated.
    for (let branch = panel; branch && branch !== document.body; branch = branch.parentElement) {
      for (const node of branch.parentElement.children) {
        if (node === branch || node === backdrop || !(node instanceof HTMLElement)) continue;
        isolation.set(node, node.inert); node.inert = true;
      }
    }
  };
  const layout = () => {
    const hasRoster = eligible() || (small.matches ? drawer === roster && opener === draft : desktopMembersRequested);
    navToggle.hidden = !small.matches;
    navToggle.setAttribute('aria-expanded', String(drawer === navigation));
    membersToggle.hidden = !hasRoster;
    membersToggle.setAttribute('aria-expanded', String(hasRoster && (small.matches ? drawer === roster : desktopMembers)));
    navigation.hidden = small.matches && drawer !== navigation;
    if (navigation.hidden && account) account.open = false;
    if (roster) roster.hidden = !hasRoster || (small.matches ? drawer !== roster : !desktopMembers);
    root.classList.toggle('workspace-no-roster', !roster || roster.hidden || small.matches);
    if (membersStatus) {
      // Keep one live region visible while the unavailable/collapsed panel cannot show it.
      const contextual = roster.hidden && !window.SudaRoster?.current;
      const home = contextual ? form.parentElement : membersStatusHome;
      if (membersStatus.parentElement !== home) {
        const next = contextual ? document.getElementById('composer-notices') : home.querySelector('#member-whois, #members-list');
        home.insertBefore(membersStatus, next);
      }
    }
  };
  function closeDrawer(returnFocus = true) {
    if (!drawer) return;
    const old = drawer, target = opener, saved = position;
    if (old === navigation && account) account.open = false;
    drawer = opener = position = null;
    release();
    old.classList.remove('workspace-drawer-open'); old.removeAttribute('aria-modal');
    const role = originalRoles.get(old);
    if (role === null) old.removeAttribute('role'); else old.setAttribute('role', role);
    backdrop.hidden = true; delete document.body.dataset.historyCovered;
    layout(); restore(saved);
    if (returnFocus) {
      if (!focus(target)) fallbackFocus();
      // Return to the opener's visible screen area after a zoomed viewport was panned.
      document.activeElement?.scrollIntoView({block: 'nearest', inline: 'nearest'});
    }
    notify();
  }
  function openDrawer(panel, trigger) {
    if (!small.matches || drawer === panel) return;
    closeDrawer(false);
    // Details and completion keep their native behavior with the drawers closed.
    if (details) details.open = false;
    if (document.getElementById('nickname-completion')?.hidden === false)
      document.getElementById('draft').dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape', bubbles: true}));
    position = capture(); drawer = panel; opener = trigger;
    document.body.dataset.historyCovered = 'true';
    panel.classList.add('workspace-drawer-open'); panel.setAttribute('role', 'dialog'); panel.setAttribute('aria-modal', 'true');
    backdrop.hidden = false; sizeDrawer(); layout(); isolate(panel);
    focus(focusable(panel)[0]) || focus(panel); notify();
  }
  function showDesktopMembers(open, requested = false) {
    const saved = capture();
    desktopMembers = open; desktopMembersRequested = requested;
    layout(); restore(saved); notify();
  }
  function revealMembers(trigger) {
    if (small.matches) openDrawer(roster, trigger);
    else {
      showDesktopMembers(true, trigger === draft);
      if (trigger === draft && focus(membersHeading)) revealFocus(membersHeading, roster);
    }
  }
  if (roster) window.SudaRevealMembers = revealMembers;
  navToggle.addEventListener('click', () => {
    if (drawer === navigation) closeDrawer();
    else openDrawer(navigation, navToggle);
  });
  membersToggle.addEventListener('click', () => {
    if (drawer === roster) closeDrawer();
    else if (!small.matches && desktopMembers) {
      showDesktopMembers(false);
      if (membersToggle.hidden) focus(draft);
    } else revealMembers(membersToggle);
  });
  backdrop.addEventListener('click', () => closeDrawer());
  document.addEventListener('keydown', event => {
    if (event.defaultPrevented || document.querySelector('dialog:modal')) return;
    if (event.key === 'Escape') {
      if (event.target === document.getElementById('draft') &&
          document.getElementById('nickname-completion')?.hidden === false) return;
      const nested = event.target instanceof Element ? event.target.closest('details[open]') : null;
      if (nested && (drawer ? drawer.contains(nested) : details?.contains(nested))) {
        event.preventDefault(); event.stopPropagation(); nested.open = false;
        focus(nested.querySelector('summary')); notify(); return;
      }
    }
    if (!drawer) {
      if (event.key === 'Escape' && details?.open) {
        event.preventDefault(); details.open = false; focus(details.querySelector('summary')); notify();
      }
      return;
    }
    if (event.key === 'Escape') { event.preventDefault(); event.stopPropagation(); closeDrawer(); }
    else if (event.key === 'Tab' && !event.ctrlKey && !event.altKey && !event.metaKey) {
      const items = focusable(drawer), index = items.indexOf(document.activeElement);
      event.preventDefault();
      if (!items.length) focus(drawer);
      else {
        const next = index < 0 ? event.shiftKey ? items.length - 1 : 0 :
          (index + (event.shiftKey ? -1 : 1) + items.length) % items.length;
        focus(items[next]);
      }
    }
  }, true);
  document.addEventListener('pointerdown', event => {
    if (!drawer && details?.open && !details.contains(event.target) && !document.querySelector('dialog:modal')) {
      details.open = false; notify();
    }
  });
  document.addEventListener('focusin', event => {
    if (!drawer || document.querySelector('dialog:modal')) return;
    if (drawer.contains(event.target)) revealFocus(event.target);
    else focus(focusable(drawer)[0]) || focus(drawer);
  });
  for (const panel of panels) {
    panel.tabIndex = -1;
    // Follow actual links with their original href; never substitute local selection.
    panel.addEventListener('click', event => { if (drawer === panel && event.target.closest('a[href]')) closeDrawer(); });
  }
  const refresh = () => {
    const active = document.activeElement;
    if (drawer === roster && opener !== draft && !eligible()) closeDrawer();
    layout();
    if (active && !visible(active) && (active === membersToggle || roster?.contains(active))) fallbackFocus();
    if (drawer && !drawer.contains(document.activeElement) && !document.querySelector('dialog:modal'))
      focus(focusable(drawer)[0]) || focus(drawer);
    notify();
    revealFocus(document.activeElement, drawer || (!small.matches && !roster?.hidden ? roster : null));
  };
  for (const name of ['roster', 'roster-stale', 'conversation-scope', 'disconnected', 'resume'])
    document.addEventListener('sudagureum:' + name, refresh);
  document.addEventListener('sudagureum:transport', event => {
    if (!event.detail.startsWith('Session expired')) { refresh(); return; }
    const composerDrawer = drawer === roster && opener === draft;
    const focusExpiry = composerDrawer || desktopMembersRequested && roster.contains(document.activeElement);
    desktopMembersRequested = false;
    if (composerDrawer) closeDrawer(false);
    else refresh();
    if (focusExpiry && !focus(document.getElementById('live-status')) && !focus(draft)) fallbackFocus();
  });
  small.addEventListener('change', () => {
    const active = document.activeElement;
    closeDrawer(); layout();
    if (active && !visible(active)) {
      if (!account?.contains(active) || !focus(account.querySelector('summary'))) fallbackFocus();
    }
    notify();
  });
  const resized = () => {
    // Visual viewport changes (including zoom and the keyboard) retain the current drawer and focus.
    sizeDrawer();
    if (drawer && !visible(document.activeElement)) focus(focusable(drawer)[0]) || focus(drawer);
    else if (drawer) revealFocus(document.activeElement);
    notify();
  };
  window.addEventListener('resize', resized);
  window.visualViewport?.addEventListener('resize', resized);
  window.visualViewport?.addEventListener('scroll', resized, {passive: true});
  document.body.dataset.workspaceEnhanced = 'true'; layout(); notify();
})();

(() => {
  const overlay = document.getElementById('history-nickname-overlay');
  if (!overlay) return;
  const log = document.getElementById('history-log');
  const table = document.getElementById('history-messages');
  const selector = '.history-nickname';
  const clipped = label => label.scrollWidth > label.clientWidth;
  let hovered = null, focused = null, dismissed = null, frame = 0, pointer = null;

  const refresh = () => {
    frame = 0;
    if (hovered && labelInCell(document.elementFromPoint(pointer.x, pointer.y)) !== hovered) hovered = null;
    const label = hovered || focused;
    if (!label?.isConnected || label === dismissed || label.closest('[inert], .member-menu[open]') || !clipped(label)) {
      overlay.hidden = true;
      return;
    }

    const viewport = window.visualViewport, margin = 8;
    const left = (viewport?.offsetLeft ?? 0) + margin;
    const top = (viewport?.offsetTop ?? 0) + margin;
    const right = left + (viewport?.width ?? document.documentElement.clientWidth) - 2 * margin;
    const bottom = top + (viewport?.height ?? document.documentElement.clientHeight) - 2 * margin;
    const anchor = label.getBoundingClientRect(), scrollport = log.getBoundingClientRect();
    if (right <= left || bottom <= top ||
        anchor.bottom <= Math.max(top, scrollport.top + log.clientTop) ||
        anchor.top >= Math.min(bottom, scrollport.top + log.clientTop + log.clientHeight) ||
        anchor.right <= left || anchor.left >= right) {
      overlay.hidden = true;
      return;
    }

    overlay.textContent = label.textContent;
    overlay.dataset.nicknameColor = label.dataset.nicknameColor;
    overlay.style.maxWidth = Math.min(512, right - left) + 'px';
    overlay.style.maxHeight = bottom - top + 'px';
    overlay.hidden = false;
    const bounds = overlay.getBoundingClientRect();
    const y = anchor.bottom + bounds.height + 4 <= bottom ? anchor.bottom + 4 : anchor.top - bounds.height - 4;
    overlay.style.left = Math.max(left, Math.min(anchor.right - bounds.width, right - bounds.width)) + 'px';
    overlay.style.top = Math.max(top, Math.min(y, bottom - bounds.height)) + 'px';
  };
  const schedule = () => { if (!frame) frame = requestAnimationFrame(refresh); };
  const sizes = new ResizeObserver(entries => {
    for (const {target} of entries) {
      if (target.tagName === 'SUMMARY') continue;
      if (clipped(target)) target.tabIndex = 0;
      else target.removeAttribute('tabindex');
    }
    if (hovered || focused) schedule();
  });
  const observeLabel = label => {
    if (label.tagName !== 'SUMMARY' && label.closest('tr[data-archive-id]') &&
        window.SudaPeers?.validNickname(label.textContent)) {
      const menu = memberMenu(label.textContent, true);
      label.replaceWith(menu); label = menu.firstElementChild;
    }
    colorNickname(label); sizes.observe(label);
  };

  for (const label of table.querySelectorAll(selector)) observeLabel(label);

  // Archive refreshes and local attempts can move or replace rows.
  const labelsIn = node => {
    if (!(node instanceof Element)) return [];
    return node.matches(selector) ? [node] : node.querySelectorAll(selector);
  };
  new MutationObserver(records => {
    for (const record of records) {
      if (record.target instanceof Element && record.target.matches(selector)) colorNickname(record.target);
      for (const node of record.removedNodes)
        for (const label of labelsIn(node)) sizes.unobserve(label);
      for (const node of record.addedNodes)
        for (const label of labelsIn(node)) observeLabel(label);
    }
    if (hovered && !hovered.isConnected) hovered = null;
    if (focused && !focused.isConnected) focused = null;
    if (!overlay.hidden || hovered || focused) schedule();
  }).observe(table, {childList: true, subtree: true});

  const labelInCell = target => target instanceof Element
    ? target.closest('td:nth-child(2)')?.querySelector(selector) ?? null : null;
  table.addEventListener('pointerover', event => {
    if (event.pointerType === 'touch') return;
    pointer = {x: event.clientX, y: event.clientY};
    const label = labelInCell(event.target);
    if (hovered === label) return;
    hovered = label;
    dismissed = null;
    schedule();
  });
  table.addEventListener('pointermove', event => {
    if (event.pointerType !== 'touch') pointer = {x: event.clientX, y: event.clientY};
  });
  table.addEventListener('pointerout', event => {
    if (!hovered || labelInCell(event.relatedTarget) === hovered) return;
    hovered = null;
    schedule();
  });
  table.addEventListener('focusin', event => {
    if (!event.target.matches(selector)) return;
    focused = event.target;
    dismissed = null;
    schedule();
  });
  table.addEventListener('focusout', event => {
    if (event.target !== focused) return;
    focused = null;
    schedule();
  });
  document.addEventListener('keydown', event => {
    if (event.key === 'Escape' && !overlay.hidden) {
      dismissed = hovered || focused;
      overlay.hidden = true;
    }
  }, true);
  const moved = () => { if (hovered || focused) schedule(); };
  document.addEventListener('sudagureum:visibility', moved);
  document.addEventListener('scroll', moved, {capture: true, passive: true});
  window.addEventListener('resize', moved);
  window.visualViewport?.addEventListener('resize', moved);
  window.visualViewport?.addEventListener('scroll', moved, {passive: true});
})();
