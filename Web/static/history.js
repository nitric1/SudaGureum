'use strict';
(() => {
  const form = document.getElementById('composer');
  if (!form) return;
  const channel = form.elements.channel.value;
  const latestUrl = form.dataset.latest;
  const draft = document.getElementById('draft');
  const send = document.getElementById('send');
  const feedback = document.getElementById('send-status');
  const availability = document.getElementById('send-availability');
  const channelFeedback = document.getElementById('channel-feedback');
  const table = document.getElementById('history-messages');
  const collection = document.getElementById('collection');
  const topic = document.getElementById('channel-topic');
  const liveStatus = document.getElementById('live-status');
  const arrivals = document.getElementById('new-messages');
  const earlier = table.dataset.earlier === 'true';
  let following = !earlier, unread = 0;
  const atLiveEnd = () => document.documentElement.scrollHeight - window.scrollY - window.innerHeight <= 64;
  const showArrivals = () => {
    arrivals.textContent = 'New messages (' + unread + ')';
    arrivals.hidden = unread === 0;
  };
  const capturePosition = () => {
    for (const y of [window.innerHeight / 2, 24, window.innerHeight - 24]) {
      for (const x of [16, window.innerWidth / 2]) {
        const element = document.elementFromPoint(x, y);
        const row = element?.closest('[data-archive-id]');
        if (row) return {element: row, top: row.getBoundingClientRect().top};
      }
    }
    return null;
  };
  window.addEventListener('scroll', () => {
    if (earlier) return;
    following = atLiveEnd();
    if (following) { unread = 0; showArrivals(); queueRead(); }
  }, {passive: true});
  arrivals.addEventListener('click', () => {
    if (earlier) { window.location.assign(latestUrl); return; }
    following = true; unread = 0; showArrivals();
    window.scrollTo(0, document.documentElement.scrollHeight);
    queueRead();
  });
  if (following) window.scrollTo(0, document.documentElement.scrollHeight);
  const storageKey = 'SudaGureumDraft:' + form.dataset.scope;
  let pending = null, lastAttempt = null, revision = 0, stopped = false, available = false, posting = false;
  let cursor = table.dataset.cursor, sendRevision = table.dataset.revision, collectionCursor = collection.dataset.cursor;
  let topicRevision = topic.dataset.revision;
  const gapList = document.getElementById('collection-gaps');
  const gaps = new Map(Array.from(gapList.children, node => [node.dataset.gapId, node]));
  const compareIds = (a, b) => a.length - b.length || a.localeCompare(b);
  let lookingUp = false, lookupTimer = null, lookupFailures = 0;
  const checkSubmission = document.getElementById('check-submission');
  let readTimer = null, readFrame = null, reading = false, readFailures = 0;
  let confirmedRead = '0', readRejected = false, liveCaughtUp = false;
  let recovering = false, recoveredIncoming = 0;
  const beginRecovery = () => {
    if (!recovering) recoveredIncoming = 0;
    recovering = true;
  };
  const rows = new Set(Array.from(table.querySelectorAll('[data-archive-id]'), row => row.dataset.archiveId));
  const outcomes = new Map(), recoveries = new Set();
  const registerOutcomes = root => root.querySelectorAll('[data-submission-id]').forEach(node => {
    const id = node.dataset.submissionId;
    if (!outcomes.has(id)) outcomes.set(id, new Set());
    outcomes.get(id).add(node);
  });
  registerOutcomes(document);
  const save = () => {
    try { sessionStorage.setItem(storageKey, JSON.stringify({draft: draft.value, pending, lastAttempt, revision})); return true; }
    catch (_) { return false; }
  };
  try {
    const saved = JSON.parse(sessionStorage.getItem(storageKey));
    if (saved) {
      draft.value = saved.draft || ''; pending = saved.pending || null;
      lastAttempt = saved.lastAttempt || null; revision = saved.revision || 0;
    }
  } catch (_) {}
  const updateSend = () => { send.disabled = stopped || !available || !!pending; };
  const show = value => { feedback.textContent = value; };
  const unknown = 'Send outcome unknown';
  const stop = () => {
    stopped = true; available = false; clearTimeout(readTimer); clearTimeout(lookupTimer);
    if (readFrame !== null) cancelAnimationFrame(readFrame);
    updateSend();
  };
  window.addEventListener('pagehide', () => { save(); stop(); });
  document.addEventListener('sudagureum:resume', () => { stopped = false; beginRecovery(); });
  document.getElementById('sign-out').addEventListener('submit', stop);
  document.getElementById('leave-channel')?.addEventListener('submit', () => {
    save(); stop(); availability.textContent = 'Leaving the channel. Your draft remains editable.';
  });
  const displayedBoundary = () => {
    if (stopped || readRejected || earlier || !liveCaughtUp || document.visibilityState !== 'visible' ||
        !following || !atLiveEnd()) return null;
    // The live cursor also advances on older pages. Only actual rendered conversation rows can be acknowledged.
    const last = table.tBodies[0].lastElementChild;
    if (!last?.dataset.archiveId) return null;
    const bounds = last.getBoundingClientRect();
    return bounds.bottom > 0 && bounds.bottom <= window.innerHeight + 1 ? last.dataset.archiveId : null;
  };
  const queueRead = (delay = 0) => {
    if (stopped || readRejected || reading) return;
    clearTimeout(readTimer);
    readTimer = setTimeout(() => {
      if (readFrame !== null) cancelAnimationFrame(readFrame);
      readFrame = requestAnimationFrame(() => { readFrame = null; acknowledgeDisplayed(); });
    }, delay);
  };
  const acknowledgeDisplayed = async () => {
    const displayed = displayedBoundary();
    if (reading || !displayed || compareIds(displayed, confirmedRead) <= 0) return;
    reading = true;
    let retryDelay = 0;
    const readEpoch = window.SudaLive.epoch;
    try {
      const result = await window.SudaLive.request('conversation.read', {server: form.dataset.server, channel, displayed});
      if (stopped || readEpoch !== window.SudaLive.epoch || result.epoch !== readEpoch) return;
      if (result.channel !== channel || compareIds(result.read_position, displayed) < 0)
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
      if (next && compareIds(next, confirmedRead) > 0) queueRead(retryDelay);
    }
  };
  const outcomeText = result => {
    if (result.feedback_pending) return 'Waiting for IRC feedback…';
    if (result.state === 'sent') return result.detail || '';
    if (result.state === 'failed') return result.detail || 'Send failed';
    return result.state === 'unknown' ? unknown : 'Sending…';
  };
  const present = result => {
    const text = outcomeText(result);
    for (const node of outcomes.get(result.id) || []) {
      node.textContent = text;
      node.hidden = !text;
    }
  };
  const showAttempt = result => {
    present(result);
    if (result.state !== 'failed' && result.state !== 'unknown' || recoveries.has(result.id)) return;
    recoveries.add(result.id);
    const item = document.createElement('div');
    const status = document.createElement('p'); status.dataset.submissionId = result.id;
    status.textContent = result.state === 'unknown' ? unknown : result.detail || 'Send failed';
    const text = document.createElement('pre'); text.textContent = result.text;
    const button = document.createElement('button'); button.type = 'button'; button.dataset.recoverId = result.id;
    button.textContent = 'Use text as draft';
    button.onclick = () => { draft.value = result.text; ++revision; save(); draft.focus(); };
    item.append(status, text, button); document.getElementById('updated-attempts').prepend(item);
    registerOutcomes(item);
  };
  const retainAttempt = attempt => {
    lastAttempt = attempt;
    const recover = document.getElementById('recover-attempt');
    recover.hidden = false;
    recover.onclick = () => { draft.value = attempt.text; ++revision; save(); draft.focus(); };
  };
  const settle = result => {
    showAttempt(result);
    if (!pending || pending.id !== result.id || posting) return;
    const attempt = pending;
    if (result.state === 'pending' || result.feedback_pending) {
      show(outcomeText(result)); return;
    }
    if (result.state === 'sent') {
      if (revision === attempt.revision && draft.value === attempt.text) draft.value = '';
      show(result.detail || 'Sent to IRC.'); lastAttempt = null;
    } else {
      show(result.state === 'unknown' ? unknown + (result.detail && result.detail !== unknown ? '. ' + result.detail : '') : result.detail || 'Send failed');
      retainAttempt(attempt);
    }
    pending = null; clearTimeout(lookupTimer); checkSubmission.hidden = true; save(); updateSend();
  };
  draft.addEventListener('input', () => { ++revision; save(); });
  document.querySelectorAll('[data-recover-id]').forEach(button => {
    recoveries.add(button.dataset.recoverId);
    button.addEventListener('click', async () => {
      try {
        const result = await window.SudaLive.request('submission.get', {server: form.dataset.server, channel, id: button.dataset.recoverId});
        if (stopped) return;
        draft.value = result.text; ++revision; save(); draft.focus();
      } catch (error) { show(error.message); }
    });
  });
  const lookupPending = async () => {
    clearTimeout(lookupTimer);
    if (stopped || posting || lookingUp || !pending) return;
    const id = pending.id; lookingUp = true; checkSubmission.hidden = true;
    try {
      const result = await window.SudaLive.request('submission.get', {server: form.dataset.server, channel, id});
      if (!stopped) { lookupFailures = 0; settle(result); }
    } catch (error) {
      if (!stopped && pending?.id === id) {
        show(unknown + '. The submitted text is retained.');
        if (error.code === 'submission_not_found') { retainAttempt(pending); pending = null; save(); updateSend(); }
        else if (++lookupFailures < 3) lookupTimer = setTimeout(lookupPending, 1500 * 2 ** (lookupFailures - 1));
        else checkSubmission.hidden = false;
      }
    } finally {
      lookingUp = false;
    }
  };
  checkSubmission.onclick = () => { lookupFailures = 0; lookupPending(); };
  form.addEventListener('submit', async event => {
    event.preventDefault();
    if (pending || stopped || !available) return;
    const bytes = crypto.getRandomValues(new Uint8Array(16));
    pending = {id: Array.from(bytes, b => b.toString(16).padStart(2, '0')).join(''), text: draft.value, revision};
    if (!save()) { pending = null; show('The attempt could not be saved in this tab. Keep your draft and retry.'); return; }
    posting = true; lookupFailures = 0; checkSubmission.hidden = true; save(); updateSend(); show('Sending…');
    try {
      const result = await window.SudaLive.request('submission.send', {server: form.dataset.server, channel, id: pending.id, text: pending.text});
      posting = false;
      if (!stopped) settle(result);
    } catch (error) {
      if (stopped) { show(error.message); return; }
      if (!error.code || error.code === 'unavailable') show(unknown + '. Checking the saved result…');
      else { show(error.message); retainAttempt(pending); pending = null; save(); updateSend(); }
    } finally { posting = false; lookupPending(); }
  });
  const node = (tag, text) => { const result = document.createElement(tag); if (text !== undefined) result.textContent = text; return result; };
  const utc = stamp => new Date(Number(stamp)).toISOString().replace('T', ' ').slice(0, 19);
  const renderMessage = message => {
    const row = node('tr'); row.id = 'message-' + message.id; row.dataset.archiveId = message.id;
    const textCell = node('td'), pre = node('pre');
    let action = message.text.startsWith('\x01') ? message.text.slice(1).replace(/\x01$/, '') : null;
    if (action !== null && !action.includes('\x01') && /^ACTION(?: |$)/i.test(action))
      pre.append(node('em', '* ' + message.sender + action.slice(6)));
    else pre.textContent = message.text;
    textCell.append(pre);
    if (message.submission) {
      const outcome = node('p'); outcome.dataset.submissionId = message.submission;
      const value = {state: message.outcome === 'awaiting_feedback' ? 'sent' : message.outcome,
        feedback_pending: message.outcome === 'awaiting_feedback', detail: message.error};
      outcome.textContent = outcomeText(value); outcome.hidden = !outcome.textContent; textCell.append(outcome);
    }
    row.append(node('td', utc(message.timestamp)), node('td', message.sender), textCell); registerOutcomes(row); return row;
  };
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
        const query = {channel};
        if (gap.after_message !== '9223372036854775807') query.before = String(BigInt(gap.after_message) + 1n);
        link.href = '/history?' + new URLSearchParams(query); item.append(link);
      }
      gaps.set(gap.id, item); gapList.append(item);
    }
    document.getElementById('collection-interruptions').hidden = false;
  };
  let received = cursor;
  const applyConversation = result => {
    if (stopped || result.channel !== channel || result.server !== form.dataset.server) return;
    const followAtApply = following && atLiveEnd(), position = followAtApply ? null : capturePosition();
    const state = result.state;
    if (result.history === 'recent') {
      // A vanished boundary explicitly replaces recent history; an older HTTPS passage stays readable.
      if (!earlier) { table.tBodies[0].replaceChildren(); rows.clear(); }
      received = '0';
      recovering = false; recoveredIncoming = 0;
    }
    topic.dataset.state = state.topic.state; topic.dataset.revision = state.topic.revision;
    document.getElementById('topic-status').textContent = state.topic.state === 'current' ? 'Current topic.' :
      state.topic.state === 'last_known' ? 'Last known topic.' : 'Waiting for topic from IRC.';
    const topicText = document.getElementById('topic-text'); topicText.hidden = state.topic.text === null;
    topicText.textContent = state.topic.text === null ? '' : state.topic.text || 'No topic is set.';
    let arrived = 0;
    for (const message of result.entries) {
      const isNew = compareIds(message.id, received) > 0;
      if (!rows.has(message.id)) {
        if (!earlier) { table.tBodies[0].append(renderMessage(message)); document.getElementById('history-empty')?.setAttribute('hidden', ''); }
        rows.add(message.id); if (isNew && message.direction === 'incoming') ++arrived;
      }
      if (isNew) received = message.id;
    }
    const collectionText = {waiting: 'Waiting to join the channel for the first time.', collecting: 'Collecting messages.',
      interrupted: 'Collection stopped. Waiting to rejoin the channel.', absent: 'Collection is paused by choice.',
      unknown: 'Collection status is unavailable. Check the server logs.'};
    document.getElementById('collection-status').textContent = collectionText[state.collection.state];
    const membership = state.membership;
    const labels = {joined: 'Joined', refused: 'Join refused: ' + membership.reason, leaving: 'Leaving', archived: 'Archived', stopped: 'Server stopped'};
    document.getElementById('membership-status').textContent = labels[membership.state] ||
      (membership.reason ? 'Joining: ' + membership.reason + ' Retrying automatically.' : 'Joining');
    const leave = document.getElementById('leave-channel');
    if (leave) {
      leave.hidden = !['joined', 'joining', 'refused', 'stopped'].includes(membership.state);
      leave.querySelector('button').textContent = ['joined', 'stopped'].includes(membership.state) ? 'Leave channel' : 'Cancel join';
    }
    const rejoin = document.getElementById('rejoin-channel'); if (rejoin) rejoin.hidden = membership.state !== 'archived';
    if (result.reset === 'durable_position_unavailable') { gapList.replaceChildren(); gaps.clear(); }
    for (const gap of state.collection.gaps) renderGap(gap);
    available = state.send.available;
    channelFeedback.textContent = state.send.feedback;
    availability.textContent = available ? 'Ready to send.' : 'Waiting for confirmed channel entry. Your draft remains editable.';
    for (const attempt of state.submissions.changes)
      settle({...attempt, state: attempt.state === 'awaiting_feedback' ? 'sent' : attempt.state,
        feedback_pending: attempt.state === 'awaiting_feedback', detail: attempt.error});
    cursor = result.position.message; table.dataset.cursor = cursor; liveCaughtUp = !result.more;
    if (followAtApply) { following = true; unread = 0; window.scrollTo(0, document.documentElement.scrollHeight); }
    else {
      unread += arrived;
      if (position?.element.isConnected) window.scrollBy(0, position.element.getBoundingClientRect().top - position.top);
    }
    showArrivals(); queueRead(); updateSend();
    if (recovering) { recoveredIncoming += arrived; recovering = result.more; }
    liveStatus.textContent = result.more ? 'Catching up…' : recoveredIncoming ?
      'Recovered ' + recoveredIncoming + ' incoming message' + (recoveredIncoming === 1 ? '.' : 's.') : 'History is up to date.';
  };
  document.addEventListener('sudagureum:transport', event => {
    liveStatus.textContent = event.detail;
    if (event.detail.startsWith('Session expired')) { stop(); availability.textContent = event.detail; }
  });
  document.addEventListener('sudagureum:disconnected', () => {
    beginRecovery();
    available = false; updateSend(); liveCaughtUp = false;
    availability.textContent = 'Connection status unavailable. Your draft remains editable.';
    if (pending) show(unknown + '. The submitted text is retained.');
  });
  document.addEventListener('sudagureum:connected', () => lookupPending());
  window.SudaLive.subscribe('conversation', {server: form.dataset.server, channel}, applyConversation,
    {server: form.dataset.server, channel, epoch: 'https', message: cursor, submission: sendRevision, gap: collectionCursor, send: '0'});
  window.addEventListener('online', () => queueRead());
  window.addEventListener('resize', () => queueRead());
  document.addEventListener('visibilitychange', () => queueRead());
  const readLayout = new ResizeObserver(() => queueRead());
  readLayout.observe(document.body);
  queueRead();
  if (pending) show(unknown + '. Checking the saved result…');
  else if (lastAttempt) retainAttempt(lastAttempt);
})();