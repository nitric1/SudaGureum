#include "Common.h"

#include "Application.h"

#include "Archive.h"
#include "Configure.h"
#include "Default.h"
#include "DB.h"
#include "IrcClient.h"
#include "IrcParser.h"
#include "Log.h"
#include "SCrypt.h"
#include "Session.h"
#include "User.h"
#include "Utility.h"
#include "HttpServer.h"

namespace SudaGureum
{
    Application::Application()
        : daemonized_(false)
    {
    }

    namespace
    {
        constexpr std::string_view SessionCookie = "__Host-SudaGureumSession";

        void webResponse(HttpResponse &response, uint16_t status, const std::string &body)
        {
            response.status_ = status;
            response.headers_ = {{"Content-Type", "text/html; charset=UTF-8"},
                {"Cache-Control", "no-store"}, {"Referrer-Policy", "no-referrer"},
                {"Content-Security-Policy", "default-src 'none'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'"},
                {"X-Content-Type-Options", "nosniff"}};
            const auto page = "<!doctype html><html lang=\"en\"><meta charset=\"utf-8\">"
                "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                "<title>SudaGureum</title><body><h1>SudaGureum</h1>" + body + "</body></html>";
            response.body_.assign(page.begin(), page.end());
        }

        void redirect(HttpResponse &response, const char *target)
        {
            webResponse(response, 303, "<p>Continue using the page link.</p>");
            response.headers_.emplace("Location", target);
        }

        void signInPage(HttpResponse &response, uint16_t status = 200, bool failed = false)
        {
            webResponse(response, status, std::string(failed ? "<p>Incorrect user ID or password.</p>" : "") +
                "<h2>Sign in</h2><form method=\"post\" action=\"/login\">"
                "<p><label>User ID <input name=\"user_id\" autocomplete=\"username\" required></label></p>"
                "<p><label>Password <input type=\"password\" name=\"password\" autocomplete=\"current-password\" required></label></p>"
                "<button type=\"submit\">Sign in</button></form>");
        }

        bool allowMethod(const HttpRequest &request, HttpResponse &response, HttpRequest::Method method)
        {
            if(request.method_ == method) return true;
            webResponse(response, 405, "<p>Method not allowed.</p>");
            response.headers_.emplace("Allow", method == HttpRequest::Method::GET ? "GET" : "POST");
            return false;
        }

        std::string htmlText(std::string_view text)
        {
            std::string escaped;
            for(char character : text)
            {
                switch(character)
                {
                case '&': escaped += "&amp;"; break;
                case '<': escaped += "&lt;"; break;
                case '>': escaped += "&gt;"; break;
                case '"': escaped += "&quot;"; break;
                case '\'': escaped += "&#39;"; break;
                default: escaped += character;
                }
            }
            return escaped;
        }

        void writeSubmission(rapidjson::Writer<rapidjson::StringBuffer> &json, const Submission &value)
        {
            value.writeResult(json);
        }

        void submissionResponse(HttpResponse &response, uint16_t status, const std::optional<Submission> &submission,
            const std::string &error = "")
        {
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            json.StartObject();
            json.Key("error"); json.String(error);
            if(submission) writeSubmission(json, *submission);
            json.EndObject();
            webResponse(response, status, "");
            response.headers_["Content-Type"] = "application/json; charset=UTF-8";
            response.body_.assign(buffer.GetString(), buffer.GetString() + buffer.GetSize());
        }

        bool onlyParameters(const HttpRequest::Queries &parameters, const std::set<std::string, LessCaseInsensitive> &allowed)
        {
            return std::ranges::all_of(parameters, [&parameters, &allowed](const auto &parameter)
                { return allowed.contains(parameter.first) && parameters.count(parameter.first) == 1; });
        }

        bool knownBoundary(const HttpRequest::Queries &parameters, const std::string &name, int64_t &knownThrough)
        {
            knownThrough = 0;
            const auto parameter = parameters.find(name);
            if(parameter == parameters.end()) return true;
            const auto &value = parameter->second;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), knownThrough);
            return parameters.count(name) == 1 && !value.empty() &&
                std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; }) &&
                parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size();
        }

        bool positiveBoundary(const HttpRequest::Queries &parameters, const std::string &name, int64_t &id)
        {
            return knownBoundary(parameters, name, id) && (id > 0 || !parameters.contains(name));
        }

        struct Conversation
        {
            User::Server server_;
            ChannelRecord channel_;
        };

        std::optional<Conversation> resolveConversation(const User &user, const HttpRequest::Queries &parameters,
            HttpResponse &response)
        {
            std::optional<int64_t> selected;
            if(auto parameter = parameters.find("channel"); parameter != parameters.end())
            {
                int64_t id = 0;
                const auto &value = parameter->second;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), id);
                if(parameters.count("channel") != 1 || value.empty() ||
                    !std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; }) ||
                    parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || id <= 0)
                {
                    submissionResponse(response, 400, std::nullopt, "Invalid channel reference."); return std::nullopt;
                }
                selected = id;
            }
            const auto servers = user.servers();
            for(const auto &server : servers)
            {
                if(!selected && !server.originalProfile_) continue;
                for(const auto &channel : server.catalog_.channels_)
                    if(selected ? channel.id_ == *selected : channel.channel_ == server.catalog_.initialChannel_)
                        return Conversation{server, channel};
            }
            submissionResponse(response, 404, std::nullopt, "Channel not found.");
            return std::nullopt;
        }

        std::string historyUrl(std::optional<int64_t> channel, std::optional<int64_t> before = std::nullopt)
        {
            std::string target = "/history";
            if(before) target += "?before=" + std::to_string(*before);
            if(channel) target += std::string(before ? "&" : "?") + "channel=" + std::to_string(*channel);
            return target;
        }

        const char *topicState(const User::TopicInfo &topic)
        {
            return topic.current_ ? "current" : topic.text_ ? "last_known" : "waiting";
        }

        const char *topicStatusText(const User::TopicInfo &topic)
        {
            return topic.current_ ? "Current topic." : topic.text_ ? "Last known topic." : "Waiting for topic from IRC.";
        }

        std::string topicHtml(const User::TopicInfo &topic)
        {
            return "<section id=\"channel-topic\" aria-label=\"Channel topic\" data-state=\"" + std::string(topicState(topic)) +
                "\" data-revision=\"" + std::to_string(topic.revision_) + "\"><h3>Topic</h3>"
                "<p id=\"topic-status\" role=\"status\">" + topicStatusText(topic) + "</p>"
                "<p id=\"topic-text\"" + (topic.text_ ? std::string{} : " hidden") + ">" +
                (topic.text_ ? htmlText(topic.text_->empty() ? "No topic is set." : *topic.text_) : std::string{}) + "</p></section>";
        }

        void writeTopic(rapidjson::Writer<rapidjson::StringBuffer> &json, const User::TopicInfo &topic)
        {
            json.StartObject();
            json.Key("state"); json.String(topicState(topic));
            json.Key("text");
            if(topic.text_) json.String(*topic.text_); else json.Null();
            json.Key("revision"); json.String(std::to_string(topic.revision_));
            json.EndObject();
        }

        const std::string LiveScript = R"JS('use strict';
(() => {
  if (window.SudaLive) return;
  const subscriptions = new Map(), requests = new Map();
  const compare = (a, b) => a.length - b.length || a.localeCompare(b);
  let socket = null, timer = null, serial = 0, failures = 0, stopped = false, expired = false;
  let epoch = null, unreadRevision = '0', probe = null, connectionVersion = 0;
  const emit = (name, detail) => document.dispatchEvent(new CustomEvent('sudagureum:' + name, {detail}));
  const status = text => emit('transport', text);
  const cancelRequests = () => {
    for (const request of requests.values()) if (typeof request !== 'string') request.reject(new Error('Live connection interrupted.'));
    requests.clear();
  };
  const stop = () => {
    stopped = true; ++connectionVersion; clearTimeout(timer); cancelRequests(); if (probe) probe.abort();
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
      emit('account', data);
      selected.epoch = data.epoch; selected.revision = data.revision;
    } else {
      // Reject an older complete delivery even when a fixture or proxy delays its application.
      const previous = selected.position;
      if (data.mode === 'live' && previous?.epoch === data.position.epoch && ['message', 'submission', 'gap', 'send'].some(
          key => compare(data.position[key], previous[key]) < 0)) return;
      selected.apply(data);
      selected.position = data.position;
    }
  };
  const open = (kind, selected) => {
    selected.generation = kind + '-' + crypto.randomUUID(); selected.revision = '0'; selected.epoch = null;
    const id = String(++serial), params = {...selected.params, generation: selected.generation};
    if (kind === 'conversation' && selected.position) params.position = selected.position;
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
        } else {
          const kind = requests.get(envelope.id); if (!kind) return;
          requests.delete(envelope.id);
          if (typeof kind !== 'string') {
            if (envelope.type === 'error') {
              const code = envelope.error.code;
              const messages = {invalid_content: 'Enter one nonempty line within the IRC byte limit, without protocol or CTCP delimiters.',
                submission_conflict: 'This submission ID already belongs to different text.',
                submission_not_found: 'Submission not found.', conversation_not_found: 'Channel not found.',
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
      socket = null; cancelRequests(); status('Live updates paused. Reconnecting…');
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
    request(op, params) {
      if (stopped || socket?.readyState !== WebSocket.OPEN) return Promise.reject(new Error('Live connection unavailable.'));
      return new Promise((resolve, reject) => {
        const id = String(++serial);
        const deadline = setTimeout(() => { requests.delete(id); reject(new Error('Live request timed out.')); }, 15000);
        requests.set(id, {resolve: data => { clearTimeout(deadline); resolve(data); },
          reject: error => { clearTimeout(deadline); reject(error); }});
        try { socket.send(JSON.stringify({type: 'request', id, op, params})); }
        catch (error) { requests.delete(id); clearTimeout(deadline); reject(error); }
      });
    },
    subscribe(kind, params, apply, position = null) {
      const selected = {params, apply, position}; subscriptions.set(kind, selected);
      if (socket?.readyState === WebSocket.OPEN) open(kind, selected);
      else if (!socket && !stopped) { clearTimeout(timer); timer = setTimeout(reconnect, 0); }
    },
    get epoch() { return epoch; },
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
  panel.append(button, ' ', status); document.body.append(panel);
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
    const active = initialized && !disposed && online && form && document.visibilityState === 'visible' && document.hasFocus();
    const name = active ? focusedName(form.dataset.server, form.elements.channel.value) : null;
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
            const target = new URL('/history?channel=' + mention.channel + '&message=' + mention.message + '#message-' + mention.message, location.origin);
            const locks = await navigator.locks.query();
            const focused = locks.held.some(lock => lock.name === focusedName(mention.server, mention.channel));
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
    // Invoke permission directly in this explicit gesture, before any asynchronous storage or locking.
    const permission = !desired && Notification.permission === 'default' ? Notification.requestPermission() : Promise.resolve(Notification.permission);
    button.disabled = true;
    try {
      const granted = await permission;
      if (desired) {
        await state(value => { value.enabled = false; }); closeShown();
        await synchronize(); bus?.postMessage('changed'); return;
      }
      await navigator.locks.request(lockName('work'), async () => {
        if (!online || disposed) return;
        const current = await state();
        if (current.enabled) { await state(value => { value.enabled = false; }); closeShown(); }
        else if (granted === 'granted') {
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
})();)JS";

        const std::string ChannelsScript = R"JS('use strict';
(() => {
  const unreadOnly = !!document.getElementById('unread-list');
  const list = document.getElementById(unreadOnly ? 'unread-list' : 'channel-list');
  const serverList = document.getElementById('server-list'), mentions = document.getElementById('mention-list');
  if (!list && !serverList && !mentions) return;
  const scope = (list || serverList || mentions).dataset.unreadScope;
  const compare = (a, b) => a.length - b.length || a.localeCompare(b);
  const node = (tag, text) => { const value = document.createElement(tag); if (text !== undefined) value.textContent = text; return value; };
  const rows = new Map(Array.from(list?.children || [], row => [row.dataset.channelId, row]));
  const csrf = document.querySelector('input[name="csrf"]')?.value;
  const history = document.getElementById('history-messages');
  const joins = document.getElementById('server-joins');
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
    for (const [name, value] of Object.entries({csrf, server: server.key, ...(channel ? {name: channel.name} : {})})) {
      const input = node('input'); input.type = 'hidden'; input.name = name; input.value = value; form.append(input);
    }
    if (channel) { form.dataset.joinChannel = channel.id; form.hidden = channel.membership.state !== 'refused'; }
    else {
      const text = node('label', 'Channel '), input = node('input'); input.name = 'name'; input.required = true;
      input.autocomplete = 'off'; text.append(input); const paragraph = node('p'); paragraph.append(text); form.append(paragraph);
    }
    const text = node('label', 'Channel key (optional) '), key = node('input'); key.type = 'password'; key.name = 'key'; key.autocomplete = 'off';
    text.append(key); const paragraph = node('p'); paragraph.append(text); form.append(paragraph);
    const button = node('button', channel ? 'Retry join' : 'Join'); button.type = 'submit'; form.append(button); return form;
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
    const counts = new Map(state.unread.channels.map(row => [row.channel, row.count]));
    const order = [];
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
      if (joins && !Array.from(joins.children).some(item => item.dataset.serverJoin === server.key)) {
        const item = node('div'); item.dataset.serverJoin = server.key; const title = node('h3', 'Join on ');
        title.append(label(server)); item.append(title, joinForm(server)); joins.append(item);
      }
      if (!list) continue;
      for (const channel of server.channels) {
        const count = counts.get(channel.id) || '0'; let item = rows.get(channel.id);
        if (unreadOnly && count === '0') { if (item) { item.remove(); rows.delete(channel.id); } continue; }
        if (!item) {
          item = node('li'); item.dataset.channelId = channel.id;
          const link = node('a'); link.href = '/history?channel=' + channel.id; const channelName = node('span', channel.name); channelName.dataset.channelName = '';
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
      for (const [index, row] of order.entries()) if (list.children[index] !== row) list.insertBefore(row, list.children[index] || null);
      list.dataset.unreadRevision = state.unread.revision;
      if (unreadOnly) document.getElementById('unread-empty').hidden = !!order.length;
    }
    const profiles = new Map(state.servers.map(server => [server.key, server]));
    for (const text of document.querySelectorAll('[data-server-label]')) {
      const server = profiles.get(text.dataset.serverLabel); if (server && text.textContent !== server.label) text.textContent = server.label;
    }
    // Keep the same message and its viewport offset when navigation above it changes.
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
      if (!row) { row = node('li'); row.dataset.messageId = entry.message; row.dataset.channelId = entry.channel; row.append(node('a')); }
      const server = profiles.get(entry.server), channel = server?.channels.find(channel => channel.id === entry.channel);
      const link = row.firstElementChild; link.href = entry.target;
      let action = entry.text.startsWith('\x01') ? entry.text.slice(1).replace(/\x01$/, '') : null;
      const preview = action !== null && !action.includes('\x01') && /^ACTION(?: |$)/i.test(action) ? '* ' + entry.sender + action.slice(6) : entry.sender + ': ' + entry.text;
      const text = (server?.label || entry.server) + ' / ' + (channel?.name || '') + ' — ' + preview;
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
    const channel = state.unread.channels.find(row => row.channel === result.channel);
    if (channel && compare(result.read_position, channel.read_position) >= 0) {
      channel.read_position = result.read_position; channel.count = result.unread;
      state.unread.revision = result.unread_revision;
      state.mentions.entries = state.mentions.entries.filter(entry => entry.channel !== result.channel || compare(entry.message, result.read_position) > 0);
      updateCatalog(); updateMentions();
    }
  };
  const connectReadChannel = () => {
    if (scope && typeof BroadcastChannel !== 'undefined') {
      try { readChannel = new BroadcastChannel('sudagureum:read:' + scope); } catch (_) {}
    }
    if (readChannel) readChannel.onmessage = event => {
      const result = event.data, decimal = value => typeof value === 'string' && /^(0|[1-9][0-9]*)$/.test(value);
      if (result && decimal(result.channel) && decimal(result.read_position) && decimal(result.unread) && decimal(result.unread_revision)) applyRead(result);
    };
  };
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
})();)JS";

        const std::string HistoryScript = R"JS('use strict';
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
})();)JS";

        std::string historyMessageHtml(const LogLine &message)
        {
            if(const auto action = ircActionText(message.message_))
                return "<em>* " + htmlText(message.nickname_) + htmlText(*action) + "</em>";
            return htmlText(message.message_);
        }

        std::string historyRowHtml(const LogLine &message)
        {
            std::string outcome;
            if(message.sendState_)
            {
                std::string status;
                switch(*message.sendState_)
                {
                case Submission::Pending: status = "Sending…"; break;
                case Submission::AwaitingFeedback: status = "Waiting for IRC feedback…"; break;
                case Submission::Failed: status = "Send failed: " + message.sendError_; break;
                case Submission::Unknown: status = "Send outcome unknown"; break;
                case Submission::Sent: status = message.sendError_; break;
                }
                outcome = "<p data-submission-id=\"" + htmlText(message.submissionId_) +
                    (status.empty() ? "\" hidden>" : "\">") + htmlText(status) + "</p>";
            }
            return "<tr id=\"message-" + std::to_string(message.id_) + "\" data-archive-id=\"" + std::to_string(message.id_) + "\"><td>" +
                std::format("{:%F %T}", std::chrono::floor<std::chrono::seconds>(message.time_)) +
                "</td><td>" + htmlText(message.nickname_) + "</td><td><pre>" + historyMessageHtml(message) + "</pre>" + outcome + "</td></tr>";
        }

        std::string collectionStatusText(CollectionInfo::State state)
        {
            switch(state)
            {
            case CollectionInfo::Waiting: return "Waiting to join the channel for the first time.";
            case CollectionInfo::Collecting: return "Collecting messages.";
            case CollectionInfo::Interrupted: return "Collection stopped. Waiting to rejoin the channel.";
            case CollectionInfo::Absent: return "Collection is paused by choice.";
            default: return "Collection status is unavailable. Check the server logs.";
            }
        }

        std::string collectionGapHtml(const CollectionGap &gap, std::optional<int64_t> channel = std::nullopt)
        {
            auto utc = [](std::chrono::system_clock::time_point time)
            {
                return std::format("{:%F %T} UTC", std::chrono::floor<std::chrono::seconds>(time));
            };
            std::string body = "<li data-gap-id=\"" + std::to_string(gap.id_) + "\">";
            if(gap.reason_ == CollectionGap::PlannedAbsence)
                body += "Planned absence began: " + utc(gap.stoppedAt_) + ". ";
            else if(gap.uncertainStart_)
                body += "Last confirmed activity: " + utc(gap.stoppedAt_) + ". The interruption time is unknown. ";
            else body += "Collection stopped: " + utc(gap.stoppedAt_) + ". ";
            if(gap.reason_ == CollectionGap::Outage && gap.leftAt_)
                body += "Deliberate absence requested: " + utc(*gap.leftAt_) + ". ";
            body += gap.resumedAt_ ? "Resumed: " + utc(*gap.resumedAt_) + ". " : "Not yet resumed. ";
            if(gap.afterMessageId_ == 0) body += "Before the first archived message.";
            else
            {
                const auto target = historyUrl(channel, gap.afterMessageId_ == std::numeric_limits<int64_t>::max() ?
                    std::nullopt : std::optional(gap.afterMessageId_ + 1));
                body += "<a href=\"" + htmlText(target) + "\">Messages before this " +
                    (gap.reason_ == CollectionGap::PlannedAbsence ? "absence" : "interruption") + "</a>";
            }
            return body + "</li>";
        }

        std::string collectionHtml(const CollectionInfo &collection, std::optional<int64_t> channel = std::nullopt)
        {
            std::string body = "<section aria-label=\"Collection status\"><p id=\"collection-status\">" +
                collectionStatusText(collection.state_) + "</p></section>";
            body += "<section id=\"collection-interruptions\" aria-label=\"Collection interruptions\"" +
                std::string(collection.gaps_.empty() ? " hidden" : "") + "><h3>Collection interruptions and absences (UTC)</h3>"
                "<p>Messages sent while collection was stopped may be missing.</p><ol id=\"collection-gaps\">";
            for(const auto &gap : collection.gaps_) body += collectionGapHtml(gap, channel);
            return body + "</ol></section>";
        }

        std::string membershipStatusText(const User::MembershipInfo &info)
        {
            switch(info.state_)
            {
            case User::MembershipInfo::Joined: return "Joined";
            case User::MembershipInfo::Refused: return "Join refused: " + info.reason_;
            case User::MembershipInfo::Leaving: return "Leaving";
            case User::MembershipInfo::Archived: return "Archived";
            case User::MembershipInfo::Stopped: return "Server stopped";
            default: return info.reason_.empty() ? "Joining" : "Joining: " + info.reason_ + " Retrying automatically.";
            }
        }

        std::string joinFormHtml(const UserContext &context, const std::string &serverName,
            const ChannelRecord *channel = nullptr, bool retry = false)
        {
            std::string form = "<form method=\"post\" action=\"/join\"";
            if(channel) form += " data-join-channel=\"" + std::to_string(channel->id_) + "\"" + (retry ? "" : " hidden");
            form += "><input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">";
            form += "<input type=\"hidden\" name=\"server\" value=\"" + htmlText(serverName) + "\">";
            if(channel) form += "<input type=\"hidden\" name=\"name\" value=\"" + htmlText(channel->channel_) + "\">";
            else form += "<p><label>Channel <input name=\"name\" autocomplete=\"off\" required></label></p>";
            form += "<p><label>Channel key (optional) <input type=\"password\" name=\"key\" autocomplete=\"off\"></label></p>";
            return form + "<button type=\"submit\">" + (channel ? "Retry join" : "Join") + "</button></form>";
        }

        bool canLeave(const User::MembershipInfo &membership)
        {
            return membership.state_ == User::MembershipInfo::Joined || membership.state_ == User::MembershipInfo::Joining ||
                membership.state_ == User::MembershipInfo::Refused || membership.state_ == User::MembershipInfo::Stopped;
        }

        std::string partFormHtml(const UserContext &context, const ChannelRecord &channel, const User::MembershipInfo &membership)
        {
            return "<form id=\"leave-channel\" method=\"post\" action=\"/part\"" + std::string(canLeave(membership) ? "" : " hidden") +
                "><input type=\"hidden\" name=\"channel\" value=\"" + std::to_string(channel.id_) + "\">"
                "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">"
                "<button type=\"submit\">" + (membership.state_ == User::MembershipInfo::Joined ||
                    membership.state_ == User::MembershipInfo::Stopped ? "Leave channel" : "Cancel join") + "</button></form>";
        }

        std::string rejoinFormHtml(const UserContext &context, const ChannelRecord &channel, const User::MembershipInfo &membership)
        {
            return "<form id=\"rejoin-channel\" method=\"post\" action=\"/rejoin\"" +
                std::string(membership.state_ == User::MembershipInfo::Archived ? "" : " hidden") +
                "><input type=\"hidden\" name=\"channel\" value=\"" + std::to_string(channel.id_) + "\">"
                "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">"
                "<p><label>Channel key (optional) <input type=\"password\" name=\"key\" autocomplete=\"off\"></label></p>"
                "<button type=\"submit\">Rejoin</button></form>";
        }

        std::string serverLabelHtml(const User::Server &server)
        {
            return "<span data-server-label=\"" + htmlText(server.name_) + "\">" + htmlText(server.label_) + "</span>";
        }

        void writeServerLabel(rapidjson::Writer<rapidjson::StringBuffer> &json, const User::Server &server)
        {
            json.Key("key"); json.String(server.name_);
            json.Key("name"); json.String(server.displayName_);
            if(server.label_ != server.displayName_) { json.Key("label"); json.String(server.label_); }
        }

        std::string channelListRowHtml(const UserContext &context, const User::Server &server,
            const ChannelRecord &channel, int64_t unread, const User::MembershipInfo &membership)
        {
            const auto id = std::to_string(channel.id_);
            const auto count = std::to_string(unread);
            return "<li data-channel-id=\"" + id + "\"><a href=\"" + historyUrl(channel.id_) + "\">" +
                serverLabelHtml(server) + " / " + htmlText(channel.channel_) + "</a>"
                " <span data-unread-channel=\"" + id + "\" data-count=\"" + count + "\">Unread: " + count + "</span>"
                " <span data-membership-channel=\"" + id + "\">" + htmlText(membershipStatusText(membership)) + "</span>" +
                joinFormHtml(context, server.name_, &channel, membership.state_ == User::MembershipInfo::Refused) + "</li>";
        }

        std::string unreadListRowHtml(const User::Server &server, const ChannelRecord &channel, int64_t unread)
        {
            const auto id = std::to_string(channel.id_);
            const auto count = std::to_string(unread);
            return "<li data-channel-id=\"" + id + "\"><a href=\"" + historyUrl(channel.id_) + "\">" +
                serverLabelHtml(server) + " / <span data-channel-name>" + htmlText(channel.channel_) + "</span></a>"
                " <span data-unread-channel=\"" + id + "\" data-count=\"" + count + "\">Unread: " + count + "</span></li>";
        }

        struct UnreadListRow
        {
            ChannelUnread unread_;
            std::string html_;
        };

        std::vector<UnreadListRow> unreadListRows(const User::ServerSet &servers, const UnreadSnapshot &snapshot)
        {
            std::unordered_map<int64_t, const ChannelUnread *> counts;
            for(const auto &unread : snapshot.channels_)
                if(unread.count_ > 0) counts.emplace(unread.channelId_, &unread);
            std::vector<UnreadListRow> rows;
            rows.reserve(counts.size());
            for(const auto &server : servers)
            {
                for(const auto &channel : server.catalog_.channels_)
                {
                    const auto count = counts.find(channel.id_);
                    if(count != counts.end())
                        rows.push_back({*count->second, unreadListRowHtml(server, channel, count->second->count_)});
                }
            }
            return rows;
        }

        std::string unreadListHtml(User &user, const UserContext &context)
        {
            std::string rows;
            const auto snapshot = user.archive().unreadCounts();
            for(const auto &row : unreadListRows(user.servers(), snapshot)) rows += row.html_;
            return "<p><a href=\"/servers\">Servers</a> / <a href=\"/channels\">Channels</a> / <a href=\"/mentions\">Unread mentions</a></p>"
                "<section aria-label=\"Unread channels\"><h2>Unread channels</h2><ul id=\"unread-list\" data-unread-revision=\"" +
                std::to_string(snapshot.revision_) + "\" data-unread-scope=\"" + htmlText(context.unreadScope()) + "\">" +
                rows + "</ul><p id=\"unread-empty\"" + (rows.empty() ? std::string{} : " hidden") +
                ">No unread channels.</p></section><script src=\"/live.js\" defer></script><script src=\"/channels.js\" defer></script>";
        }

        void writeUnreadListSnapshot(rapidjson::Writer<rapidjson::StringBuffer> &json, User &user,
            const UserContext &context, const UnreadSnapshot &snapshot)
        {
            const auto servers = user.servers();
            json.Key("unread_scope"); json.String(context.unreadScope());
            json.Key("unread_revision"); json.String(std::to_string(snapshot.revision_));
            json.Key("channels"); json.StartArray();
            for(const auto &row : unreadListRows(servers, snapshot))
            {
                json.StartObject();
                json.Key("channel"); json.String(std::to_string(row.unread_.channelId_));
                json.Key("read_position"); json.String(std::to_string(row.unread_.readPosition_));
                json.Key("unread"); json.String(std::to_string(row.unread_.count_));
                json.Key("row_html"); json.String(row.html_);
                json.EndObject();
            }
            json.EndArray();
            json.Key("server_names"); json.StartArray();
            for(const auto &server : servers)
            {
                json.StartObject();
                writeServerLabel(json, server);
                json.EndObject();
            }
            json.EndArray();
        }

        bool mentionList(const HttpRequest &request, HttpResponse &response, bool updates)
        {
            if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
            UserContext context;
            if(!context.authorize(sessionKeyFromRequest(request)))
            {
                if(updates) submissionResponse(response, 401, std::nullopt, "Sign in to continue.");
                else redirect(response, "/login");
                return true;
            }
            int64_t before = 0;
            if(!onlyParameters(request.queries_, {"before"}) || !positiveBoundary(request.queries_, "before", before))
            {
                if(updates) submissionResponse(response, 400, std::nullopt, "Invalid mention cursor.");
                else webResponse(response, 400, "<p>Invalid mention cursor.</p><p><a href=\"/mentions\">Unread mentions</a></p>");
                return true;
            }
            const auto user = Users::instance().user(context.userId());
            const auto snapshot = user->archive().unreadMentions(50,
                before ? std::optional(before) : std::nullopt);
            const auto servers = user->servers();
            std::string rows;
            for(const auto &mention : snapshot.mentions_)
            {
                const auto server = servers.find(mention.serverName_);
                if(server == servers.end()) continue;
                const auto id = std::to_string(mention.id_);
                const auto channel = std::to_string(mention.channelId_);
                const auto action = ircActionText(mention.message_);
                const auto preview = action ? "* " + htmlText(mention.nickname_) + htmlText(*action) :
                    htmlText(mention.nickname_) + ": " + htmlText(mention.message_);
                rows += "<li data-message-id=\"" + id + "\" data-channel-id=\"" + channel + "\"><a href=\"/history?channel=" +
                    channel + "&amp;message=" + id + "#message-" + id + "\">" + htmlText(server->label_) + " / " +
                    htmlText(mention.channel_) + " — " + preview + "</a></li>";
            }
            const std::string older = snapshot.more_ ? "/mentions?before=" + std::to_string(snapshot.mentions_.back().id_) : "";
            if(updates)
            {
                rapidjson::StringBuffer buffer;
                rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                json.StartObject();
                json.Key("unread_scope"); json.String(context.unreadScope());
                json.Key("unread_revision"); json.String(std::to_string(snapshot.revision_));
                json.Key("rows_html"); json.String(rows);
                json.Key("older"); json.String(older);
                json.EndObject();
                webResponse(response, 200, "");
                response.headers_["Content-Type"] = "application/json; charset=UTF-8";
                response.body_.assign(buffer.GetString(), buffer.GetString() + buffer.GetSize());
            }
            else
            {
                webResponse(response, 200, "<p>Signed in as " + htmlText(context.userId()) + "</p>"
                    "<p><a href=\"/servers\">Servers</a> / <a href=\"/channels\">Channels</a> / "
                    "<a href=\"/unread-channels\">Unread channels</a></p><h2>Unread mentions</h2>" +
                    (before ? std::string("<p><a href=\"/mentions\">Latest mentions</a></p>") : "") +
                    "<ul id=\"mention-list\" data-unread-scope=\"" + htmlText(context.unreadScope()) +
                    "\" data-unread-revision=\"" + std::to_string(snapshot.revision_) + "\">" + rows +
                    "</ul><p id=\"mentions-empty\"" + (rows.empty() ? "" : " hidden") +
                    ">No unread mentions on this page.</p><p><a id=\"older-mentions\"" +
                    (older.empty() ? " hidden" : " href=\"" + older + "\"") + ">Older mentions</a></p>"
                    "<form method=\"post\" action=\"/logout\"><button type=\"submit\">Sign out</button></form>"
                    "<script src=\"/live.js\" defer></script><script src=\"/channels.js\" defer></script>");
                response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                    " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
            }
            return true;
        }

        void writeUnreadSnapshot(rapidjson::Writer<rapidjson::StringBuffer> &json, User &user,
            const UserContext &context, const UnreadSnapshot &snapshot, int64_t knownThrough)
        {
            const auto servers = user.servers();
            std::unordered_map<int64_t, std::pair<const User::Server *, const ChannelRecord *>> catalog;
            for(const auto &server : servers)
                for(const auto &channel : server.catalog_.channels_)
                    catalog.emplace(channel.id_, std::pair(&server, &channel));
            json.Key("unread_scope"); json.String(context.unreadScope());
            json.Key("unread_revision"); json.String(std::to_string(snapshot.revision_));
            json.Key("channels"); json.StartArray();
            for(const auto &unread : snapshot.channels_)
            {
                json.StartObject();
                json.Key("channel"); json.String(std::to_string(unread.channelId_));
                json.Key("read_position"); json.String(std::to_string(unread.readPosition_));
                json.Key("unread"); json.String(std::to_string(unread.count_));
                if(auto found = catalog.find(unread.channelId_); found != catalog.end())
                {
                    const auto [server, channel] = found->second;
                    const auto membership = user.membershipInfo(server->name_, channel->channel_);
                    json.Key("membership_status"); json.String(membershipStatusText(membership));
                    json.Key("join_retry"); json.Bool(membership.state_ == User::MembershipInfo::Refused);
                    if(unread.channelId_ > knownThrough)
                    {
                        json.Key("row_html"); json.String(channelListRowHtml(context, *server, *channel, unread.count_, membership));
                    }
                }
                json.EndObject();
            }
            json.EndArray();
        }

        std::string serverJoinHtml(const User::Server &server, const UserContext &context)
        {
            return "<div data-server-join=\"" + htmlText(server.name_) + "\"><h3>Join on " + serverLabelHtml(server) +
                "</h3>" + joinFormHtml(context, server.name_) + "</div>";
        }

        std::string serverListRowHtml(const User::Server &server, const UserContext &context);

        const char *serverConnectionState(const IrcClient::ConnectionInfo &info)
        {
            switch(info.state_)
            {
            case IrcClient::ConnectionInfo::Stopped: return "stopped";
            case IrcClient::ConnectionInfo::Connecting: return "connecting";
            case IrcClient::ConnectionInfo::Connected: return "connected";
            case IrcClient::ConnectionInfo::WaitingToRetry: return "waiting_to_retry";
            default: return "needs_attention";
            }
        }

        const char *serverConnectionStatus(const IrcClient::ConnectionInfo &info)
        {
            switch(info.state_)
            {
            case IrcClient::ConnectionInfo::Stopped: return "Stopped";
            case IrcClient::ConnectionInfo::Connecting: return "Connecting";
            case IrcClient::ConnectionInfo::Connected: return "Connected";
            case IrcClient::ConnectionInfo::WaitingToRetry: return "Waiting to retry";
            default: return "Needs attention";
            }
        }

        void writeServerNames(rapidjson::Writer<rapidjson::StringBuffer> &json, const User &user,
            const UserContext &context, int64_t knownServers, bool includeSettings = false)
        {
            const auto servers = user.servers();
            json.Key("server_names"); json.StartArray();
            for(const auto &server : servers)
            {
                json.StartObject();
                writeServerLabel(json, server);
                json.Key("edit_revision"); json.String(server.editRevision_);
                if(includeSettings)
                {
                    json.Key("settings"); json.StartObject();
                    json.Key("host"); json.String(server.host_);
                    json.Key("port"); json.String(std::to_string(server.port_));
                    json.Key("tls"); json.String(server.ssl_ ? "1" : "0");
                    json.Key("nickname"); json.String(server.nicknames_.front());
                    json.EndObject();
                    json.Key("password_set"); json.Bool(!server.connectionOptions_.serverPassword_.empty());
                    json.Key("password_revision"); json.String(server.passwordRevision_);
                    json.Key("nickserv_account"); json.String(server.connectionOptions_.nickServ_.account);
                    json.Key("nickserv_password_set"); json.Bool(!server.connectionOptions_.nickServ_.password.empty());
                    json.Key("nickserv_revision"); json.String(server.nickServRevision_);
                    json.Key("startup_commands"); json.String(server.connectionOptions_.startupCommands_.text());
                    json.Key("startup_revision"); json.String(server.connectionOptions_.startupCommands_.revision());
                }
                json.Key("desired_connection"); json.Bool(server.desiredConnection_);
                json.Key("connection_state"); json.String(serverConnectionState(server.connectionInfo_));
                json.Key("connection_status"); json.String(serverConnectionStatus(server.connectionInfo_));
                json.Key("connection_diagnostic"); json.String(server.connectionInfo_.diagnostic_);
                json.Key("retry_token"); json.String(server.connectionInfo_.retryToken_);
                if(static_cast<uint64_t>(knownServers) != servers.size())
                {
                    json.Key("row_html"); json.String(serverListRowHtml(server, context));
                    json.Key("join_html"); json.String(serverJoinHtml(server, context));
                }
                json.EndObject();
            }
            json.EndArray();
        }

        std::string channelListHtml(User &user, const UserContext &context)
        {
            std::string rows;
            std::string joins;
            const auto snapshot = user.archive().unreadCounts();
            for(const auto &server : user.servers())
            {
                for(const auto &channel : server.catalog_.channels_)
                {
                    const auto unread = std::ranges::find(snapshot.channels_, channel.id_, &ChannelUnread::channelId_);
                    rows += channelListRowHtml(context, server, channel, unread == snapshot.channels_.end() ? 0 : unread->count_,
                        user.membershipInfo(server.name_, channel.channel_));
                }
                joins += serverJoinHtml(server, context);
            }
            return "<p><a href=\"/servers\">Servers</a> / <a href=\"/unread-channels\">Unread channels</a> / <a href=\"/mentions\">Unread mentions</a></p>"
                "<section aria-label=\"Channels\"><h2>Channels</h2><ul id=\"channel-list\" data-unread-revision=\"" +
                std::to_string(snapshot.revision_) + "\" data-unread-scope=\"" + htmlText(context.unreadScope()) + "\">" +
                rows + "</ul><div id=\"server-joins\">" + joins + "</div>" +
                "</section><script src=\"/live.js\" defer></script><script src=\"/channels.js\" defer></script>";
        }

        std::string serverConnectionFieldsHtml(const User::Server *server = nullptr)
        {
            return "<p><label>Host <input name=\"host\" value=\"" + htmlText(server ? server->host_ : "") + "\" required></label></p>"
                "<p><label>Port <input name=\"port\" type=\"number\" min=\"1\" max=\"65535\" value=\"" +
                std::to_string(server ? server->port_ : 6697) + "\" required></label></p>"
                "<p><label><input name=\"tls\" type=\"checkbox\" value=\"1\"" +
                (server && !server->ssl_ ? std::string{} : " checked") + "> Use TLS</label></p>"
                "<p><label>Preferred nickname <input name=\"nickname\" value=\"" +
                htmlText(server ? server->nicknames_.front() : "") + "\" required></label></p>" +
                "<p><label>Server password <input name=\"server_password\" type=\"password\" autocomplete=\"new-password\"></label></p>" +
                (server ? "<p>Saved password: <span data-password-status>" +
                    std::string(server->connectionOptions_.serverPassword_.empty() ? "Not set" : "Set") +
                    "</span>. Leave blank to keep it.</p><input type=\"hidden\" name=\"password_revision\" value=\"" +
                    htmlText(server->passwordRevision_) + "\"><p><label><input type=\"checkbox\" name=\"clear_password\" value=\"1\">"
                    " Remove saved password</label></p>" : "") +
                "<p><label>NickServ account (optional) <input name=\"nickserv_account\" value=\"" +
                htmlText(server ? server->connectionOptions_.nickServ_.account : "") + "\"></label></p>" +
                "<p><label>NickServ password <input name=\"nickserv_password\" type=\"password\" autocomplete=\"new-password\"></label></p>" +
                (server ? "<p>Saved NickServ password: <span data-nickserv-password-status>" +
                    std::string(server->connectionOptions_.nickServ_.password.empty() ? "Not set" : "Set") +
                    "</span>. Leave blank to keep it.</p><input type=\"hidden\" name=\"nickserv_revision\" value=\"" +
                    htmlText(server->nickServRevision_) + "\"><input type=\"hidden\" name=\"original_nickserv_account\" value=\"" +
                    htmlText(server->connectionOptions_.nickServ_.account) +
                    "\"><p><label><input type=\"checkbox\" name=\"clear_nickserv_password\" value=\"1\"> Remove saved NickServ password</label></p>" : "") +
                "<p><label>Startup commands (one IRC command per line)<br><textarea name=\"startup_commands\" rows=\"4\" spellcheck=\"false\">" +
                htmlText(server ? server->connectionOptions_.startupCommands_.text() : "") + "</textarea></label></p>" +
                (server ? "<input type=\"hidden\" name=\"startup_revision\" value=\"" + server->connectionOptions_.startupCommands_.revision() + "\">" : "");
        }

        std::string serverListRowHtml(const User::Server &server, const UserContext &context)
        {
                std::string rows = "<li data-server-key=\"" + htmlText(server.name_) + "\" data-edit-revision=\"" +
                    htmlText(server.editRevision_) + "\"><h3>" + serverLabelHtml(server) +
                    "</h3><p data-endpoint>" + htmlText(server.host_) + ":" + std::to_string(server.port_) +
                    (server.ssl_ ? " (TLS)" : " (plain TCP)") + "</p><p>Preferred nickname: <span data-preferred-nick>" +
                    htmlText(server.nicknames_.front()) + "</span></p><p>" +
                    "<span data-connection-choice>" + (server.desiredConnection_ ? "Connect on startup" : "Stopped") +
                    "</span>" + (server.originalProfile_ ? " · Original server" : "") + "</p>"
                    "<p data-connection-status data-state=\"" + serverConnectionState(server.connectionInfo_) +
                    "\" role=\"status\">" + serverConnectionStatus(server.connectionInfo_) + "</p>"
                    "<p data-connection-diagnostic>" + htmlText(server.connectionInfo_.diagnostic_) + "</p>"
                    "<form method=\"post\" action=\"/server/rename\">"
                    "<input type=\"hidden\" name=\"server\" value=\"" + htmlText(server.name_) + "\">"
                    "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">"
                    "<p><label>Display name <input name=\"display_name\" value=\"" + htmlText(server.displayName_) + "\" required></label></p>"
                    "<button type=\"submit\">Save name</button></form>";
                for(const auto &action : {std::string("connect"), std::string("stop")})
                    rows += "<form method=\"post\" action=\"/server/" + action + "\">"
                        "<input type=\"hidden\" name=\"server\" value=\"" + htmlText(server.name_) + "\">"
                        "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">"
                        "<button type=\"submit\">" + (action == "connect" ? "Connect" : "Stop") + "</button></form>";
                rows += "<form method=\"post\" action=\"/server/retry\" data-server-retry" +
                    std::string(server.desiredConnection_ && !server.connectionInfo_.retryToken_.empty() ? "" : " hidden") + ">"
                    "<input type=\"hidden\" name=\"server\" value=\"" + htmlText(server.name_) + "\">"
                    "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">"
                    "<input type=\"hidden\" name=\"retry_token\" value=\"" + htmlText(server.connectionInfo_.retryToken_) + "\">"
                    "<button type=\"submit\">Retry</button></form>";
                rows += "<form method=\"post\" action=\"/server/edit\">"
                    "<input type=\"hidden\" name=\"server\" value=\"" + htmlText(server.name_) + "\">"
                    "<input type=\"hidden\" name=\"original_host\" value=\"" + htmlText(server.host_) + "\">"
                    "<input type=\"hidden\" name=\"original_port\" value=\"" + std::to_string(server.port_) + "\">"
                    "<input type=\"hidden\" name=\"original_tls\" value=\"" + (server.ssl_ ? "1" : "0") + "\">"
                    "<input type=\"hidden\" name=\"original_nickname\" value=\"" + htmlText(server.nicknames_.front()) + "\">"
                    "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">" +
                    serverConnectionFieldsHtml(&server) + "<button type=\"submit\">Save connection settings</button>"
                    "<p>These settings apply on the next connection attempt. Stop and reconnect to apply them immediately.</p></form>";
                return rows + serverJoinHtml(server, context) + "</li>";
        }

        std::string serverListHtml(const User &user, const UserContext &context)
        {
            std::string rows;
            for(const auto &server : user.servers()) rows += serverListRowHtml(server, context);
            return "<h2>Servers</h2><ul id=\"server-list\" data-unread-scope=\"" + htmlText(context.unreadScope()) + "\">" + rows +
                "</ul><h3>Add server</h3><form method=\"post\" action=\"/server/add\">"
                "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">"
                "<p><label>Display name <input name=\"display_name\" required></label></p>" + serverConnectionFieldsHtml() +
                "<button type=\"submit\">Add server</button></form>"
                "<p>The new server starts stopped. Connect it, then choose a channel to join.</p>"
                "<p><a href=\"/channels\">Channels</a> / <a href=\"/unread-channels\">Unread channels</a> / <a href=\"/mentions\">Unread mentions</a></p>"
                "<script src=\"/live.js\" defer></script><script src=\"/channels.js\" defer></script>";
        }

        void channelHistory(const UserContext &context, const HttpRequest &request, HttpResponse &response)
        {
            // History keys come only from the signed-in account's saved server and channel catalogs.
            auto user = Users::instance().user(context.userId());
            if(!user)
            {
                redirect(response, "/login");
                return;
            }
            const auto conversation = resolveConversation(*user, request.queries_, response);
            if(!conversation)
            {
                webResponse(response, response.status_, "<p>This history link is invalid.</p>"
                    "<p><a href=\"/history\">Refresh to latest</a></p><p><a href=\"/channels\">Channels</a></p>");
                return;
            }
            const auto &server = conversation->server_;
            const auto &record = conversation->channel_;
            const auto &channel = record.channel_;
            const auto selector = request.queries_.contains("channel") ? std::optional(record.id_) : std::nullopt;
            const auto latestUrl = historyUrl(selector);
            int64_t beforeId = 0, messageId = 0;
            if(!onlyParameters(request.queries_, {"channel", "before", "message"}) ||
                !positiveBoundary(request.queries_, "before", beforeId) || !positiveBoundary(request.queries_, "message", messageId) ||
                (messageId && (!selector || beforeId)))
            {
                webResponse(response, 400, "<p>This history link is invalid.</p><p><a href=\"" +
                    htmlText(latestUrl) + "\">Refresh to latest</a></p>"); return;
            }
            // Capture durable progress before rendering so WSS can continue from the HTTPS message boundary.
            const auto initialRevision = user->archive().submissionChanges(server.name_, channel, 0, 0).revision_;
            const bool earlier = beforeId || messageId;
            const auto latest = earlier ? user->archive().readRecentMessages(server.name_, channel, 1) : std::vector<LogLine>{};
            // One extra matching row determines whether an earlier page exists.
            constexpr size_t pageSize = 100;
            std::vector<LogLine> messages;
            bool hasEarlier;
            if(messageId)
            {
                auto passage = user->archive().readMessageContext(server.name_, channel, messageId, pageSize / 2, pageSize / 2);
                if(!passage)
                {
                    webResponse(response, 404, "<p>Message not found in this channel.</p><p><a href=\"" +
                        htmlText(latestUrl) + "\">Refresh to latest</a></p>"); return;
                }
                messages = std::move(*passage);
                hasEarlier = messages.size() > pageSize / 2 && messages[pageSize / 2].id_ == messageId;
            }
            else
            {
                messages = beforeId ? user->archive().readEarlierMessages(server.name_, channel, beforeId, pageSize + 1) :
                    user->archive().readRecentMessages(server.name_, channel, pageSize + 1);
                hasEarlier = messages.size() > pageSize;
            }
            if(hasEarlier) messages.erase(messages.begin());
            const auto cursor = earlier ? (latest.empty() ? 0 : latest.back().id_) : (messages.empty() ? 0 : messages.back().id_);
            std::string body = "<p>Signed in as " + htmlText(context.userId()) + "</p><h2>" +
                serverLabelHtml(server) + " / " + htmlText(channel) + "</h2>"
                "<p><a href=\"" + htmlText(latestUrl) + "\">Refresh to latest</a></p>"
                "<form id=\"sign-out\" method=\"post\" action=\"/logout\"><button type=\"submit\">Sign out</button></form>";
            body += channelListHtml(*user, context);
            const auto membership = user->membershipInfo(server.name_, channel);
            body += "<p id=\"membership-status\" role=\"status\">" +
                htmlText(membershipStatusText(membership)) + "</p>";
            body += topicHtml(user->topicInfo(server.name_, channel));
            body += partFormHtml(context, record, membership);
            body += rejoinFormHtml(context, record, membership);
            const auto collection = user->collectionInfo(server.name_, channel);
            body += "<div id=\"collection\" data-cursor=\"" + std::to_string(collection.gaps_.empty() ? 0 : collection.gaps_.back().id_) +
                "\">" + collectionHtml(collection, selector) + "</div>";
            body += "<section aria-label=\"Send a message\"><h3>Send to " + htmlText(channel) + " on " + serverLabelHtml(server) + "</h3>"
                "<form id=\"composer\" method=\"post\" action=\"/send\" data-server=\"" + htmlText(server.name_) + "\" data-scope=\"" +
                htmlText(context.userId() + ":" + server.name_ + ":" + channel) + "\" data-latest=\"" + htmlText(latestUrl) + "\">"
                "<input type=\"hidden\" name=\"channel\" value=\"" + std::to_string(record.id_) + "\">"
                "<input type=\"hidden\" name=\"csrf\" value=\"" + htmlText(context.csrfToken()) + "\">"
                "<p><label>Message <input id=\"draft\" name=\"text\" autocomplete=\"off\" required></label></p>"
                "<button id=\"send\" type=\"submit\" disabled>Send</button>"
                "<p id=\"send-availability\" role=\"status\">Checking channel availability…</p>"
                "<p id=\"channel-feedback\" role=\"status\"></p>"
                "<p id=\"send-status\" role=\"status\" aria-live=\"polite\"></p></form>"
                "<button id=\"recover-attempt\" type=\"button\" hidden>Restore submitted text for editing</button>"
                "<button id=\"check-submission\" type=\"button\" hidden>Check saved send result</button>"
                "<div id=\"updated-attempts\" aria-live=\"polite\"></div>"
                "<noscript><p>Enable JavaScript to send a message.</p></noscript></section>"
                "<script src=\"/history.js\" defer></script>";
            body += "<link rel=\"stylesheet\" href=\"/history.css\"><button id=\"new-messages\" type=\"button\" hidden>New messages (0)</button>";
            body += "<p id=\"live-status\" role=\"status\">Connecting to live history…</p>";
            if(messages.empty())
                body += beforeId ? "<p id=\"history-empty\">No earlier messages.</p>" : "<p id=\"history-empty\">No messages have been received in this channel yet.</p>";
            std::string historyTable = "<table id=\"history-messages\" data-cursor=\"" + std::to_string(cursor) +
                "\" data-revision=\"" + std::to_string(initialRevision) + "\" data-earlier=\"" + (earlier ? "true" : "false") +
                "\"><caption>" + (messageId ? "Message in context" : beforeId ? "Earlier messages" : "Recent messages") + " (up to 100 on initial load)</caption>"
                "<thead><tr><th>Received (UTC)</th><th>Nickname</th><th>Message</th></tr></thead><tbody>";
            for(const auto &message : messages) historyTable += historyRowHtml(message);
            historyTable += "</tbody></table>";
            const auto attempts = user->recentSubmissions(server.name_, channel);
            if(!attempts.empty())
            {
                body += "<section aria-label=\"Send attempts\"><h3>Send attempts needing attention (up to 100)</h3><ul>";
                for(const auto &attempt : attempts)
                    body += "<li><p data-submission-id=\"" + htmlText(attempt.id_) + "\">" +
                        htmlText(attempt.state_ == Submission::Unknown ? "Send outcome unknown" :
                            attempt.state_ == Submission::Failed ? "Send failed: " + attempt.error_ :
                            attempt.state_ == Submission::Pending ? "Sending…" : attempt.error_) + "</p><pre>" + htmlText(attempt.text_) +
                        "</pre><button type=\"button\" data-recover-id=\"" + htmlText(attempt.id_) + "\">Use text as draft</button></li>";
                body += "</ul></section>";
            }
            if(hasEarlier)
                body += "<p><a href=\"" + htmlText(historyUrl(selector, messages.front().id_)) + "\">Earlier messages</a></p>";
            body += historyTable;
            webResponse(response, 200, body);
            response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self'; style-src 'self';"
                " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
        }

        std::string readPassword(const char *prompt)
        {
            std::cout << prompt << std::flush;
#ifdef _WIN32
            HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
            DWORD mode;
            if(GetConsoleMode(input, &mode))
            {
                if(!SetConsoleMode(input, mode & ~ENABLE_ECHO_INPUT))
                    throw std::runtime_error("Cannot disable password echo");
                Finally restore([input, mode]() { SetConsoleMode(input, mode); std::cout << '\n'; });
                std::wstring password;
                wchar_t character;
                DWORD read;
                while(ReadConsoleW(input, &character, 1, &read, nullptr) && read == 1)
                {
                    if(character == L'\n')
                    {
                        if(!password.empty() && password.back() == L'\r') password.pop_back();
                        return encodeUtf8(password);
                    }
                    password += character;
                    if(password.size() > 4096) break;
                }
                throw std::runtime_error("Password input was interrupted or too long");
            }
#else
            termios mode{};
            bool terminal = isatty(STDIN_FILENO);
            if(terminal && (tcgetattr(STDIN_FILENO, &mode) != 0))
                throw std::runtime_error("Cannot read terminal settings");
            auto hidden = mode;
            hidden.c_lflag &= ~ECHO;
            if(terminal && tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden) != 0)
                throw std::runtime_error("Cannot disable password echo");
            Finally restore([terminal, mode]() { if(terminal) { tcsetattr(STDIN_FILENO, TCSAFLUSH, &mode); std::cout << '\n'; } });
#endif
            // Redirected standard input is supported for local automation; never use arguments.
            std::string password;
            if(!std::getline(std::cin, password) || password.size() > 4096)
                throw std::runtime_error("Password input was interrupted or too long");
            if(!password.empty() && password.back() == '\r') password.pop_back();
            return password;
        }

        int setupAccount(const std::string &userId)
        {
            UserDB::checkExistingSchema();
            auto &db = UserDB::instance();
            if(db.hasAccount())
            {
                std::cout << "An account already exists; it was left unchanged.\n";
                return EXIT_SUCCESS;
            }
            auto password = readPassword("Password: ");
            auto confirm = readPassword("Confirm password: ");
            if(password.size() > 4096 || confirm.size() > 4096)
                throw std::runtime_error("Password must be at most 4096 UTF-8 bytes; no account was created");
            decodeUtf8(password);
            decodeUtf8(confirm);
            if(password.empty() || password != confirm)
                throw std::runtime_error("Passwords must be nonempty and match; no account was created");
            auto hash = Scrypt::crypt(password);
            if(hash.empty())
                throw std::runtime_error("Password hashing failed; no account was created");
            if(db.initializeAccount(userId, hash))
                std::cout << "Account created. Start the server without --setup-account to sign in.\n";
            else
                std::cout << "An account already exists; it was left unchanged.\n";
            return EXIT_SUCCESS;
        }

        UserEntry configuredUserEntry(const Configure &configure)
        {
            auto required = [&configure](const std::string &name)
            {
                auto value = configure.get(name);
                if(!value || value->empty())
                    throw std::runtime_error(std::format("Missing required configuration value: {}", name));
                return *value;
            };
            auto token = [&required](const std::string &name)
            {
                auto value = required(name);
                if(std::ranges::any_of(value, [](unsigned char c) { return c <= ' ' || c == 127; }))
                    throw std::runtime_error(std::format("Invalid configuration value: {} must be a single token", name));
                return value;
            };

            UserEntry entry;
            entry.userId_ = required("user_id");
            if(entry.userId_.size() > 256)
                throw std::runtime_error("Invalid user_id: expected at most 256 UTF-8 bytes");
            decodeUtf8(entry.userId_);
            UserServerInfo info;
            info.name_ = required("irc_server_name");
            info.displayName_ = info.name_;
            info.host_ = required("irc_host");
            auto nickname = required("irc_nickname");
            info.port_ = validateIrcConnectionSettings(info.host_, required("irc_port"), nickname);

            auto tls = required("irc_tls");
            if(tls != "true" && tls != "false")
                throw std::runtime_error("Invalid irc_tls: expected true or false");
            info.ssl_ = (tls == "true");
            info.encoding_ = "UTF-8";
            info.connectionOptions_.caFile_ = configure.get("irc_ca_file");
            if(auto timeout = configure.get("irc_connect_timeout_sec"))
            {
                unsigned int seconds = 0;
                const auto end = timeout->data() + timeout->size();
                const auto [next, error] = std::from_chars(timeout->data(), end, seconds);
                if(error != std::errc{} || next != end || !seconds)
                    throw std::runtime_error("Invalid irc_connect_timeout_sec: expected a positive number of seconds");
                info.connectionOptions_.registrationTimeout_ = std::chrono::seconds(seconds);
            }

            info.nicknames_ = {std::move(nickname)};

            auto channel = token("irc_channel");
            if(channel.size() < 2 || std::string_view("#&+!").find(channel.front()) == std::string_view::npos ||
                channel.find_first_of(",:") != std::string::npos)
                throw std::runtime_error("Invalid irc_channel: expected one IRC channel, such as #sudagureum");
            info.channels_ = {std::move(channel)};
            entry.servers_.insert(std::move(info));
            return entry;
        }

        void setupLogger()
        {
            Log::instance();
        }

        std::string exceptionErrorMessage()
        {
            try
            {
                throw;
            }
            catch(const std::system_error &e)
            {
                return std::format("System error: {}", e.what());
            }
            catch(const std::runtime_error &e)
            {
                return std::format("Runtime error: {}", e.what());
            }
            catch(const std::exception &e)
            {
                return std::format("Exception: {}", e.what());
            }
            catch(...)
            {
                return "Unexpected exception caught.";
            }

            return {};
        }
    }

    int Application::run(int argc, native_char_t **argv)
    {
        UserEntry userEntry;
        try // before logger setup
        {
            namespace boostpo = boost::program_options;

#ifndef _WIN32
            std::locale loc = boost::locale::generator()("");
            std::locale::global(loc);
#endif

            boostpo::options_description desc("Generic options");
            desc.add_options()
                ("help,h", "show help message")
                ("version,V", "show version info")
                ("config,c", boostpo::wvalue<std::wstring>(), "specify configure file")
                ("setup-account", "initialize the configured user's local web account and exit")
#ifndef _WIN32
                ("daemon,d", "run as daemonized mode")
#endif
                ;

            boostpo::variables_map vm;
            try
            {
                boostpo::store(boostpo::parse_command_line(argc, argv, desc), vm);
                boostpo::notify(vm);
            }
            catch(const boostpo::error &ex)
            {
                std::cerr << ex.what() << std::endl;
                return EXIT_FAILURE;
            }

            if(vm.find("help") != vm.end())
            {
                std::cout << desc << std::endl;
                return EXIT_SUCCESS;
            }

            if(vm.find("config") == vm.end())
            {
                std::cerr << "A configuration file is required; use --config <file>." << std::endl;
                return EXIT_FAILURE;
            }
            else
            {
                if(!Configure::instance().load(std::filesystem::path(vm["config"].as<std::wstring>())))
                {
                    std::cerr << "Failed to load the configuration file." << std::endl;
                    return EXIT_FAILURE;
                }
            }

            userEntry = configuredUserEntry(Configure::instance());

            if(vm.find("setup-account") != vm.end())
                return setupAccount(userEntry.userId_);

            daemonized_ = (vm.find("daemon") != vm.end());

            setupLogger();
        }
        catch(...)
        {
            std::cerr << exceptionErrorMessage() << std::endl;
            return EXIT_FAILURE;
        }

        try // after logger setup
        {
            UserDB::checkExistingSchema();
            ArchiveDB::instance();
            IrcClientPool pool;
            UserSessions::instance().setLifetime(std::chrono::seconds(
                Configure::instance().getAs<int64_t>("web_session_lifetime_sec", 86400)));
            HttpServer server(44444, true);
            registerHttpResourceProcessors(server);

            Users::instance().load(pool, userEntry);

            Finally stopWorkers([&pool, &server]()
            {
                pool.stop();
                server.stop();
                pool.join();
                server.join();
            });

            // Keep IRC state changes and signal-triggered shutdown on one worker.
            pool.run(1);
            server.run(4);
            pool.join();
        }
        catch(...)
        {
            Log::instance().error(exceptionErrorMessage());
            return EXIT_FAILURE;
        }

        return EXIT_SUCCESS;
    }

    void Application::registerHttpResourceProcessors(HttpServer &server)
    {
        server.registerResourceProcessor("/servers",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    redirect(response, "/login"); return true;
                }
                if(!request.queries_.empty())
                {
                    webResponse(response, 400, "<p>This server list link is invalid.</p>"); return true;
                }
                const auto user = Users::instance().user(context.userId());
                webResponse(response, 200, "<p>Signed in as " + htmlText(context.userId()) + "</p>" +
                    serverListHtml(*user, context) + "<form method=\"post\" action=\"/logout\"><button type=\"submit\">Sign out</button></form>");
                response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                    " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
                return true;
            });
        server.registerResourceProcessor("/server/rename",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    webResponse(response, 401, "<p>Sign in to rename a server.</p>"); return true;
                }
                if(!request.queries_.empty() || !onlyParameters(request.form_, {"server", "display_name", "csrf"}) ||
                    request.form_.count("server") != 1 || request.form_.count("display_name") != 1 || request.form_.count("csrf") != 1)
                {
                    webResponse(response, 400, "<p>Provide one server and display name.</p><p><a href=\"/servers\">Servers</a></p>"); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    webResponse(response, 403, "<p>The server form has expired. Refresh and try again.</p>"); return true;
                }
                try
                {
                    const auto user = Users::instance().user(context.userId());
                    user->renameServer(request.form_.find("server")->second, request.form_.find("display_name")->second);
                    redirect(response, "/servers");
                }
                catch(const std::out_of_range &)
                { webResponse(response, 404, "<p>Server not found.</p><p><a href=\"/servers\">Servers</a></p>"); }
                catch(const std::invalid_argument &)
                { webResponse(response, 400, "<p>Enter a nonempty UTF-8 display name without control characters.</p><p><a href=\"/servers\">Servers</a></p>"); }
                catch(const std::exception &)
                { webResponse(response, 503, "<p>The server name could not be saved. Try again.</p><p><a href=\"/servers\">Servers</a></p>"); }
                return true;
            });
        server.registerResourceProcessor("/server/add",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    webResponse(response, 401, "<p>Sign in to add a server.</p>"); return true;
                }
                if(!request.queries_.empty() || !onlyParameters(request.form_, {"display_name", "host", "port", "tls", "nickname", "server_password", "nickserv_account", "nickserv_password", "startup_commands", "csrf"}) ||
                    request.form_.count("display_name") != 1 || request.form_.count("host") != 1 ||
                    request.form_.count("port") != 1 || request.form_.count("nickname") != 1 || request.form_.count("csrf") != 1 ||
                    (request.form_.contains("tls") && request.form_.find("tls")->second != "1"))
                {
                    webResponse(response, 400, "<p>Provide one name, host, port, TLS choice and nickname.</p><p><a href=\"/servers\">Servers</a></p>"); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    webResponse(response, 403, "<p>The server form has expired. Refresh and try again.</p>"); return true;
                }
                try
                {
                    Users::instance().user(context.userId())->addServer(request.form_.find("display_name")->second,
                        request.form_.find("host")->second, request.form_.find("port")->second,
                        request.form_.contains("tls"), request.form_.find("nickname")->second,
                        request.form_.contains("server_password") ? request.form_.find("server_password")->second : "",
                        {request.form_.contains("nickserv_account") ? request.form_.find("nickserv_account")->second : "",
                         request.form_.contains("nickserv_password") ? request.form_.find("nickserv_password")->second : ""},
                        StartupCommands(request.form_.contains("startup_commands") ? request.form_.find("startup_commands")->second : ""));
                    redirect(response, "/servers");
                }
                catch(const StartupCommandError &error)
                { webResponse(response, 400, "<p>" + htmlText(error.what()) + "</p><p><a href=\"/servers\">Servers</a></p>"); }
                catch(const std::invalid_argument &)
                { webResponse(response, 400, "<p>Check the display name, host, port and nickname. A server password must be valid UTF-8, at most 504 bytes, without control characters. NickServ fields must be UTF-8 tokens without spaces or controls and fit one IRC line.</p><p><a href=\"/servers\">Servers</a></p>"); }
                catch(const std::exception &)
                { webResponse(response, 503, "<p>The server could not be added. Try again.</p><p><a href=\"/servers\">Servers</a></p>"); }
                return true;
            });
        server.registerResourceProcessor("/server/edit",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    webResponse(response, 401, "<p>Sign in to edit a server.</p>"); return true;
                }
                const auto &form = request.form_;
                const auto originals = form.count("original_host") + form.count("original_port") +
                    form.count("original_tls") + form.count("original_nickname");
                const auto password = form.find("server_password");
                const bool replace = password != form.end() && !password->second.empty();
                const bool clear = form.contains("clear_password");
                const auto account = form.find("nickserv_account"), originalAccount = form.find("original_nickserv_account");
                const auto secret = form.find("nickserv_password");
                const bool replaceNickServ = secret != form.end() && !secret->second.empty();
                const bool clearNickServ = form.contains("clear_nickserv_password");
                const bool editNickServ = replaceNickServ || clearNickServ ||
                    (account != form.end() && originalAccount != form.end() && account->second != originalAccount->second);
                if(!request.queries_.empty() || !onlyParameters(form, {"server", "host", "port", "tls", "nickname", "csrf",
                    "original_host", "original_port", "original_tls", "original_nickname", "server_password", "clear_password", "password_revision",
                    "nickserv_account", "original_nickserv_account", "nickserv_password", "clear_nickserv_password", "nickserv_revision",
                    "startup_commands", "startup_revision"}) ||
                    (form.contains("startup_commands") != form.contains("startup_revision")) ||
                    ((account == form.end()) != (originalAccount == form.end())) ||
                    (clearNickServ && (replaceNickServ || form.find("clear_nickserv_password")->second != "1")) ||
                    (editNickServ && (account == form.end() || !form.contains("nickserv_revision"))) ||
                    (clear && (replace || form.find("clear_password")->second != "1")) ||
                    ((replace || clear) && !form.contains("password_revision")) ||
                    (originals != 0 && originals != 4) ||
                    (form.contains("original_tls") && form.find("original_tls")->second != "0" && form.find("original_tls")->second != "1") ||
                    request.form_.count("server") != 1 || request.form_.count("host") != 1 ||
                    request.form_.count("port") != 1 || request.form_.count("nickname") != 1 || request.form_.count("csrf") != 1 ||
                    (request.form_.contains("tls") && request.form_.find("tls")->second != "1"))
                {
                    webResponse(response, 400, "<p>Provide one server, host, port, TLS choice and nickname.</p><p><a href=\"/servers\">Servers</a></p>"); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    webResponse(response, 403, "<p>The server form has expired. Refresh and try again.</p>"); return true;
                }
                try
                {
                    std::optional<User::ConnectionSettings> original;
                    if(originals) original = User::ConnectionSettings{form.find("original_host")->second, form.find("original_port")->second,
                        form.find("original_tls")->second == "1", form.find("original_nickname")->second};
                    std::optional<User::PasswordEdit> passwordEdit;
                    if(replace || clear) passwordEdit = User::PasswordEdit{replace ? password->second : "", form.find("password_revision")->second};
                    std::optional<User::NickServEdit> nickServ;
                    if(editNickServ)
                    {
                        nickServ = User::NickServEdit{account->second, form.find("nickserv_revision")->second, std::nullopt};
                        if(clearNickServ || replaceNickServ) nickServ->password = replaceNickServ ? secret->second : "";
                    }
                    std::optional<User::StartupCommandsEdit> startup;
                    if(form.contains("startup_commands"))
                    {
                        StartupCommands commands(form.find("startup_commands")->second);
                        const auto &originalRevision = form.find("startup_revision")->second;
                        if(commands.revision() != originalRevision)
                            startup = User::StartupCommandsEdit{std::move(commands), originalRevision};
                    }
                    if(!Users::instance().user(context.userId())->editServer(form.find("server")->second,
                        {form.find("host")->second, form.find("port")->second, form.contains("tls"), form.find("nickname")->second},
                        std::move(original), std::move(passwordEdit), std::move(nickServ), std::move(startup)))
                    {
                        webResponse(response, 409, "<p>Another edit changed the same connection setting. "
                            "Open the current settings before applying your change.</p><p><a href=\"/servers\">Servers</a></p>");
                        return true;
                    }
                    redirect(response, "/servers");
                }
                catch(const std::out_of_range &)
                { webResponse(response, 404, "<p>Server not found.</p><p><a href=\"/servers\">Servers</a></p>"); }
                catch(const StartupCommandError &error)
                { webResponse(response, 400, "<p>" + htmlText(error.what()) + "</p><p><a href=\"/servers\">Servers</a></p>"); }
                catch(const std::invalid_argument &)
                { webResponse(response, 400, "<p>Check the host, port and nickname. A server password must be valid UTF-8, at most 504 bytes, without control characters. NickServ fields must be UTF-8 tokens without spaces or controls and fit one IRC line.</p><p><a href=\"/servers\">Servers</a></p>"); }
                catch(const std::exception &)
                { webResponse(response, 503, "<p>The connection settings could not be saved. Try again.</p><p><a href=\"/servers\">Servers</a></p>"); }
                return true;
            });
        for(const auto &operation : {std::pair<std::string, bool>{"connect", true}, {"stop", false}})
            server.registerResourceProcessor("/server/" + operation.first,
                [desired = operation.second](HttpConnection &, const HttpRequest &request, HttpResponse &response)
                {
                    if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                    UserContext context;
                    if(!context.authorize(sessionKeyFromRequest(request)))
                    {
                        webResponse(response, 401, "<p>Sign in to control a server connection.</p>"); return true;
                    }
                    if(!request.queries_.empty() || !onlyParameters(request.form_, {"server", "csrf"}) ||
                        request.form_.count("server") != 1 || request.form_.count("csrf") != 1)
                    {
                        webResponse(response, 400, "<p>Provide one server.</p><p><a href=\"/servers\">Servers</a></p>"); return true;
                    }
                    if(request.form_.find("csrf")->second != context.csrfToken())
                    {
                        webResponse(response, 403, "<p>The server form has expired. Refresh and try again.</p>"); return true;
                    }
                    try
                    {
                        Users::instance().user(context.userId())->setServerConnection(request.form_.find("server")->second, desired);
                        redirect(response, "/servers");
                    }
                    catch(const std::out_of_range &)
                    { webResponse(response, 404, "<p>Server not found.</p><p><a href=\"/servers\">Servers</a></p>"); }
                    catch(const std::exception &)
                    { webResponse(response, 503, "<p>The connection choice could not be applied. Refresh and try again.</p><p><a href=\"/servers\">Servers</a></p>"); }
                    return true;
                });
        server.registerResourceProcessor("/server/retry",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    webResponse(response, 401, "<p>Sign in to retry a server connection.</p>"); return true;
                }
                if(!request.queries_.empty() || !onlyParameters(request.form_, {"server", "csrf", "retry_token"}) ||
                    request.form_.count("server") != 1 || request.form_.count("csrf") != 1 ||
                    request.form_.count("retry_token") != 1 || request.form_.find("retry_token")->second.empty() ||
                    request.form_.find("retry_token")->second.size() > 256)
                {
                    webResponse(response, 400, "<p>Provide one server and retry token.</p><p><a href=\"/servers\">Servers</a></p>"); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    webResponse(response, 403, "<p>The server form has expired. Refresh and try again.</p>"); return true;
                }
                try
                {
                    Users::instance().user(context.userId())->retryServerConnection(request.form_.find("server")->second,
                        request.form_.find("retry_token")->second);
                    redirect(response, "/servers");
                }
                catch(const std::out_of_range &)
                { webResponse(response, 404, "<p>Server not found.</p><p><a href=\"/servers\">Servers</a></p>"); }
                catch(const std::exception &)
                { webResponse(response, 503, "<p>The retry could not be applied. Refresh and try again.</p><p><a href=\"/servers\">Servers</a></p>"); }
                return true;
            });
        server.registerResourceProcessor("/channels",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    redirect(response, "/login"); return true;
                }
                if(!request.queries_.empty())
                {
                    webResponse(response, 400, "<p>This channel list link is invalid.</p>"); return true;
                }
                auto user = Users::instance().user(context.userId());
                webResponse(response, 200, "<p>Signed in as " + htmlText(context.userId()) + "</p>" +
                    channelListHtml(*user, context) + "<form method=\"post\" action=\"/logout\"><button type=\"submit\">Sign out</button></form>");
                response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                    " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
                return true;
            });
        server.registerResourceProcessor("/mentions",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response) { return mentionList(request, response, false); });
        server.registerResourceProcessor("/mentions/updates",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response) { return mentionList(request, response, true); });
        server.registerResourceProcessor("/unread-channels",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    redirect(response, "/login"); return true;
                }
                if(!request.queries_.empty())
                {
                    webResponse(response, 400, "<p>This unread channel list link is invalid.</p>"); return true;
                }
                auto user = Users::instance().user(context.userId());
                webResponse(response, 200, "<p>Signed in as " + htmlText(context.userId()) + "</p>" +
                    unreadListHtml(*user, context) + "<form method=\"post\" action=\"/logout\"><button type=\"submit\">Sign out</button></form>");
                response.headers_["Content-Security-Policy"] = "default-src 'none'; script-src 'self'; connect-src 'self';"
                    " form-action 'self'; frame-ancestors 'none'; base-uri 'none'";
                return true;
            });
        server.registerResourceProcessor("/unread-channels/updates",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue."); return true;
                }
                if(!request.queries_.empty())
                {
                    submissionResponse(response, 400, std::nullopt, "This unread channel list link is invalid."); return true;
                }
                try
                {
                    auto user = Users::instance().user(context.userId());
                    const auto snapshot = user->archive().unreadCounts();
                    rapidjson::StringBuffer buffer;
                    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                    json.StartObject();
                    writeUnreadListSnapshot(json, *user, context, snapshot);
                    json.Key("error"); json.String(""); json.EndObject();
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "application/json; charset=UTF-8";
                    response.body_.assign(buffer.GetString(), buffer.GetString() + buffer.GetSize());
                }
                catch(const std::exception &)
                { submissionResponse(response, 503, std::nullopt, "Unread channels are temporarily unavailable."); }
                return true;
            });
        server.registerResourceProcessor("/session",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                webResponse(response, context.authorize(sessionKeyFromRequest(request)) ? 204 : 401, "");
                response.body_.clear();
                return true;
            });
        server.registerResourceProcessor("/live.js",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                webResponse(response, 200, "");
                response.headers_["Content-Type"] = "text/javascript; charset=UTF-8";
                response.body_.assign(LiveScript.begin(), LiveScript.end());
                return true;
            });
        server.registerResourceProcessor("/channels.js",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue.");
                else
                {
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "text/javascript; charset=UTF-8";
                    response.body_.assign(ChannelsScript.begin(), ChannelsScript.end());
                }
                return true;
            });
        server.registerResourceProcessor("/unread",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue."); return true;
                }
                int64_t knownThrough = 0, knownServers = 0;
                const auto settings = request.queries_.find("settings");
                if(!onlyParameters(request.queries_, {"known_through", "known_servers", "settings"}) ||
                    (settings != request.queries_.end() && settings->second != "1") ||
                    !knownBoundary(request.queries_, "known_through", knownThrough) ||
                    !knownBoundary(request.queries_, "known_servers", knownServers))
                {
                    submissionResponse(response, 400, std::nullopt, "Invalid channel list boundary."); return true;
                }
                try
                {
                    auto user = Users::instance().user(context.userId());
                    const auto snapshot = user->archive().unreadCounts();
                    rapidjson::StringBuffer buffer;
                    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                    json.StartObject();
                    writeUnreadSnapshot(json, *user, context, snapshot, knownThrough);
                    writeServerNames(json, *user, context, knownServers, settings != request.queries_.end());
                    json.Key("error"); json.String(""); json.EndObject();
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "application/json; charset=UTF-8";
                    response.body_.assign(buffer.GetString(), buffer.GetString() + buffer.GetSize());
                }
                catch(const std::exception &)
                { submissionResponse(response, 503, std::nullopt, "Channel counts are temporarily unavailable."); }
                return true;
            });
        server.registerResourceProcessor("/join",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    webResponse(response, 401, "<p>Sign in to join a channel.</p>"); return true;
                }
                if(!request.queries_.empty() || !onlyParameters(request.form_, {"server", "name", "key", "csrf"}) ||
                    request.form_.count("name") != 1 || request.form_.count("csrf") != 1)
                {
                    webResponse(response, 400, "<p>Provide one channel name.</p><p><a href=\"/channels\">Channels</a></p>"); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    webResponse(response, 403, "<p>The join form has expired. Refresh and try again.</p>"); return true;
                }
                try
                {
                    auto user = Users::instance().user(context.userId());
                    const auto key = request.form_.find("key");
                    const auto target = request.form_.find("server");
                    std::string serverName;
                    if(target == request.form_.end())
                    {
                        const auto profiles = user->servers();
                        if(profiles.size() != 1)
                        {
                            webResponse(response, 400, "<p>Choose an IRC server to join this channel.</p>"
                                "<p><a href=\"/channels\">Channels</a></p>");
                            return true;
                        }
                        serverName = profiles.begin()->name_;
                    }
                    else serverName = target->second;
                    const auto channel = user->joinServerChannel(serverName, request.form_.find("name")->second,
                        key == request.form_.end() ? std::string{} : key->second);
                    redirect(response, historyUrl(channel.id_).c_str());
                }
                catch(const std::out_of_range &)
                {
                    webResponse(response, 404, "<p>Server not found.</p><p><a href=\"/servers\">Servers</a></p>");
                }
                catch(const std::domain_error &)
                {
                    webResponse(response, 409, "<p>The previous departure is still awaiting IRC confirmation. Try joining again after it finishes.</p>"
                        "<p><a href=\"/channels\">Channels</a></p>");
                }
                catch(const std::invalid_argument &)
                {
                    webResponse(response, 400, "<p>Enter one valid UTF-8 channel name and optional key within the IRC byte limit, without spaces, commas, or protocol delimiters.</p>"
                        "<p><a href=\"/channels\">Channels</a></p>");
                }
                catch(const std::exception &)
                {
                    webResponse(response, 503, "<p>The channel could not be selected. Refresh the channel list and try again.</p>"
                        "<p><a href=\"/channels\">Channels</a></p>");
                }
                return true;
            });
        server.registerResourceProcessor("/rejoin",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    webResponse(response, 401, "<p>Sign in to rejoin a channel.</p>"); return true;
                }
                if(!request.queries_.empty() || !onlyParameters(request.form_, {"channel", "key", "csrf"}) ||
                    request.form_.count("channel") != 1 || request.form_.count("csrf") != 1)
                {
                    webResponse(response, 400, "<p>Provide one channel reference and an optional key.</p>"); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    webResponse(response, 403, "<p>The rejoin form has expired. Refresh and try again.</p>"); return true;
                }
                auto user = Users::instance().user(context.userId());
                const auto conversation = resolveConversation(*user, request.form_, response);
                if(!conversation) return true;
                try
                {
                    const auto key = request.form_.find("key");
                    const auto channel = user->rejoinChannel(conversation->server_.name_, conversation->channel_.id_,
                        key == request.form_.end() ? std::string{} : key->second);
                    redirect(response, historyUrl(channel.id_).c_str());
                }
                catch(const std::domain_error &)
                {
                    webResponse(response, 409, "<p>This channel or an equivalent membership is still selected or awaiting departure confirmation.</p>"
                        "<p><a href=\"/channels\">Channels</a></p>");
                }
                catch(const std::invalid_argument &)
                {
                    webResponse(response, 400, "<p>The saved channel or supplied key cannot be used with this server.</p>");
                }
                catch(const std::exception &)
                {
                    webResponse(response, 503, "<p>The channel could not be selected. Refresh and try again.</p>");
                }
                return true;
            });
        server.registerResourceProcessor("/part",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    webResponse(response, 401, "<p>Sign in to leave a channel.</p>"); return true;
                }
                if(!request.queries_.empty() || !onlyParameters(request.form_, {"channel", "csrf"}) ||
                    request.form_.count("channel") != 1 || request.form_.count("csrf") != 1)
                {
                    webResponse(response, 400, "<p>Provide one channel reference.</p>"); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    webResponse(response, 403, "<p>The leave form has expired. Refresh and try again.</p>"); return true;
                }
                auto user = Users::instance().user(context.userId());
                const auto conversation = resolveConversation(*user, request.form_, response);
                if(!conversation) return true;
                try
                {
                    const auto channel = user->partChannel(conversation->server_.name_, conversation->channel_.id_);
                    redirect(response, historyUrl(channel.id_).c_str());
                }
                catch(const std::domain_error &)
                {
                    webResponse(response, 409, "<p>Wait for confirmed channel entry before leaving.</p>");
                }
                catch(const std::invalid_argument &)
                {
                    webResponse(response, 404, "<p>Channel not found.</p>");
                }
                catch(const std::exception &)
                {
                    webResponse(response, 503, "<p>The channel could not be left. Refresh the channel and try again.</p>");
                }
                return true;
            });
        server.registerResourceProcessor("/read",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue."); return true;
                }
                if(!request.queries_.empty() || !onlyParameters(request.form_, {"channel", "displayed", "csrf"}) ||
                    request.form_.count("channel") != 1 || request.form_.count("displayed") != 1 || request.form_.count("csrf") != 1)
                {
                    submissionResponse(response, 400, std::nullopt, "Provide one channel and displayed message boundary."); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    submissionResponse(response, 403, std::nullopt, "The page has expired. Refresh and try again."); return true;
                }
                const auto &text = request.form_.find("displayed")->second;
                int64_t displayed = 0;
                const auto parsed = std::from_chars(text.data(), text.data() + text.size(), displayed);
                if(text.empty() || !std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; }) ||
                    parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || displayed <= 0)
                {
                    submissionResponse(response, 400, std::nullopt, "Invalid displayed message boundary."); return true;
                }
                try
                {
                    auto user = Users::instance().user(context.userId());
                    const auto conversation = resolveConversation(*user, request.form_, response);
                    if(!conversation) return true;
                    const auto saved = user->archive().acknowledgeRead(conversation->server_.name_, conversation->channel_.id_, displayed);
                    if(!saved)
                    {
                        submissionResponse(response, 400, std::nullopt, "The displayed message does not belong to this channel."); return true;
                    }
                    rapidjson::StringBuffer buffer;
                    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                    json.StartObject();
                    const auto &channel = saved->channels_.front();
                    json.Key("unread_scope"); json.String(context.unreadScope());
                    json.Key("channel"); json.String(std::to_string(channel.channelId_));
                    json.Key("read_position"); json.String(std::to_string(channel.readPosition_));
                    json.Key("unread"); json.String(std::to_string(channel.count_));
                    json.Key("unread_revision"); json.String(std::to_string(saved->revision_));
                    json.Key("error"); json.String(""); json.EndObject();
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "application/json; charset=UTF-8";
                    response.body_.assign(buffer.GetString(), buffer.GetString() + buffer.GetSize());
                }
                catch(const std::exception &)
                { submissionResponse(response, 503, std::nullopt, "Reading progress could not be saved. Try again."); }
                return true;
            });
        server.registerResourceProcessor("/updates",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue."); return true;
                }
                int64_t after = 0, revision = 0, collectionAfter = 0, knownThrough = 0, knownServers = 0;
                std::string pending;
                bool valid = request.queries_.contains("after") && request.queries_.contains("revision") &&
                    onlyParameters(request.queries_, {"channel", "after", "revision", "collection_after", "pending", "known_through", "known_servers"}) &&
                    knownBoundary(request.queries_, "known_through", knownThrough) &&
                    knownBoundary(request.queries_, "known_servers", knownServers);
                for(const auto &[key, value] : request.queries_)
                {
                    if(key == "channel" || key == "known_through" || key == "known_servers") continue;
                    if(key == "pending") { pending = value; valid = valid && Submission::validId(value); }
                    else if(key == "after" || key == "revision" || key == "collection_after")
                    {
                        auto &number = key == "after" ? after : key == "revision" ? revision : collectionAfter;
                        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
                        valid = valid && !value.empty() && std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; }) &&
                            parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size();
                    }
                    else valid = false;
                }
                if(!valid)
                {
                    submissionResponse(response, 400, std::nullopt, "Invalid history cursor."); return true;
                }
                try
                {
                    auto user = Users::instance().user(context.userId());
                    const auto conversation = resolveConversation(*user, request.queries_, response);
                    if(!conversation) return true;
                    const auto &server = conversation->server_;
                    const auto &channel = conversation->channel_.channel_;
                    constexpr size_t pageSize = 100;
                    auto messages = user->archive().readLaterMessages(server.name_, channel, after, pageSize + 1);
                    const auto more = messages.size() > pageSize;
                    if(more) messages.pop_back();
                    auto changes = user->submissionChanges(server.name_, channel, revision, pageSize);
                    const auto pendingResult = pending.empty() ? std::optional<Submission>{} : user->submission(server.name_, channel, pending);
                    if(pendingResult)
                    {
                        auto found = std::ranges::find(changes.submissions_, pending, &Submission::id_);
                        if(found == changes.submissions_.end()) changes.submissions_.push_back(*pendingResult);
                        else *found = *pendingResult;
                    }
                    rapidjson::StringBuffer buffer;
                    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                    json.StartObject();
                    json.Key("channel"); json.String(std::to_string(conversation->channel_.id_));
                    writeUnreadSnapshot(json, *user, context, user->archive().unreadCounts(), knownThrough);
                    writeServerNames(json, *user, context, knownServers);
                    json.Key("topic"); writeTopic(json, user->topicInfo(server.name_, channel));
                    json.Key("messages"); json.StartArray();
                    for(const auto &message : messages)
                    {
                        json.StartObject(); json.Key("id"); json.String(std::to_string(message.id_));
                        json.Key("html"); json.String(historyRowHtml(message)); json.EndObject();
                    }
                    json.EndArray();
                    json.Key("cursor"); json.String(std::to_string(messages.empty() ? after : messages.back().id_));
                    json.Key("more"); json.Bool(more);
                    json.Key("revision"); json.String(std::to_string(changes.revision_));
                    json.Key("attempts_more"); json.Bool(changes.more_);
                    json.Key("attempts"); json.StartArray();
                    for(const auto &attempt : changes.submissions_)
                    { json.StartObject(); writeSubmission(json, attempt); json.EndObject(); }
                    json.EndArray();
                    json.Key("pending_missing"); json.Bool(!pending.empty() && !pendingResult);
                    json.Key("available"); json.Bool(user->sendAvailable(server.name_, channel));
                    json.Key("feedback"); json.String(user->sendFeedback(server.name_, channel));
                    const auto membership = user->membershipInfo(server.name_, channel);
                    json.Key("membership_status"); json.String(membershipStatusText(membership));
                    json.Key("join_retry"); json.Bool(membership.state_ == User::MembershipInfo::Refused);
                    json.Key("can_leave"); json.Bool(canLeave(membership));
                    json.Key("leave_label"); json.String(membership.state_ == User::MembershipInfo::Joined ||
                        membership.state_ == User::MembershipInfo::Stopped ? "Leave channel" : "Cancel join");
                    json.Key("can_rejoin"); json.Bool(membership.state_ == User::MembershipInfo::Archived);
                    const auto collection = user->collectionInfo(server.name_, channel, collectionAfter);
                    json.Key("collection_status"); json.String(collectionStatusText(collection.state_));
                    json.Key("gaps"); json.StartArray();
                    for(const auto &gap : collection.gaps_)
                    {
                        json.StartObject(); json.Key("id"); json.String(std::to_string(gap.id_));
                        json.Key("html"); json.String(collectionGapHtml(gap, request.queries_.contains("channel") ?
                            std::optional(conversation->channel_.id_) : std::nullopt)); json.EndObject();
                    }
                    json.EndArray();
                    json.Key("collection_cursor"); json.String(std::to_string(collection.gaps_.empty() ? collectionAfter : collection.gaps_.back().id_));
                    json.Key("collection_more"); json.Bool(collection.more_);
                    json.Key("error"); json.String(""); json.EndObject();
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "application/json; charset=UTF-8";
                    response.body_.assign(buffer.GetString(), buffer.GetString() + buffer.GetSize());
                }
                catch(const std::exception &)
                { submissionResponse(response, 503, std::nullopt, "Live history is temporarily unavailable."); }
                return true;
            });
        server.registerResourceProcessor("/send-availability",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue.");
                else
                {
                    if(!onlyParameters(request.queries_, {"channel", "after"}))
                    {
                        submissionResponse(response, 400, std::nullopt, "Invalid send revision."); return true;
                    }
                    uint64_t after = 0;
                    if(auto query = request.queries_.find("after"); query != request.queries_.end())
                    {
                        const auto &value = query->second;
                        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), after);
                        if(value.empty() || !std::ranges::all_of(value, [](char c) { return c >= '0' && c <= '9'; }) ||
                            parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
                        {
                            submissionResponse(response, 400, std::nullopt, "Invalid send revision."); return true;
                        }
                    }
                    auto user = Users::instance().user(context.userId());
                    const auto conversation = resolveConversation(*user, request.queries_, response);
                    if(!conversation) return true;
                    const auto &server = conversation->server_;
                    const auto &channel = conversation->channel_.channel_;
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "application/json; charset=UTF-8";
                    rapidjson::StringBuffer buffer;
                    rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
                    json.StartObject();
                    json.Key("available"); json.Bool(user->sendAvailable(server.name_, channel));
                    json.Key("feedback"); json.String(user->sendFeedback(server.name_, channel));
                    const auto [revision, changes] = user->sendChanges(server.name_, channel, after);
                    json.Key("revision"); json.String(std::to_string(revision));
                    json.Key("changed_ids"); json.StartArray();
                    for(const auto &id : changes) json.String(id);
                    json.EndArray();
                    json.Key("error"); json.String(""); json.EndObject();
                    response.body_.assign(buffer.GetString(), buffer.GetString() + buffer.GetSize());
                }
                return true;
            });
        server.registerResourceProcessor("/history.css",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue.");
                else
                {
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "text/css; charset=UTF-8";
                    const std::string css = "#new-messages { position: fixed; right: 1rem; bottom: 1rem; z-index: 1;"
                        " padding: .75rem 1rem; border: 2px solid currentColor; border-radius: .25rem;"
                        " background: white; color: black; box-shadow: 0 .15rem .5rem #888; }"
                        " tr:target { outline: 2px solid currentColor; outline-offset: -2px; }";
                    response.body_.assign(css.begin(), css.end());
                }
                return true;
            });
        server.registerResourceProcessor("/history.js",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                    submissionResponse(response, 401, std::nullopt, "Sign in to continue.");
                else
                {
                    webResponse(response, 200, "");
                    response.headers_["Content-Type"] = "text/javascript; charset=UTF-8";
                    response.body_.assign(HistoryScript.begin(), HistoryScript.end());
                }
                return true;
            });
        server.registerResourceProcessor("/send",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    submissionResponse(response, 401, std::nullopt, "Sign in to send."); return true;
                }
                if(!request.queries_.empty() || !onlyParameters(request.form_, {"channel", "id", "text", "csrf"}) ||
                    request.form_.count("id") != 1 || request.form_.count("text") != 1 || request.form_.count("csrf") != 1)
                {
                    submissionResponse(response, 400, std::nullopt, "Provide one message and submission ID."); return true;
                }
                if(request.form_.find("csrf")->second != context.csrfToken())
                {
                    submissionResponse(response, 403, std::nullopt, "The send form has expired. Refresh and try again."); return true;
                }
                const auto &id = request.form_.find("id")->second;
                const auto &text = request.form_.find("text")->second;
                auto user = Users::instance().user(context.userId());
                const auto conversation = resolveConversation(*user, request.form_, response);
                if(!conversation) return true;
                const auto &channel = conversation->channel_.channel_;
                if(!Submission::validId(id) || !Submission::validText(channel, text))
                {
                    submissionResponse(response, 400, std::nullopt,
                        "Enter one nonempty UTF-8 line within the IRC byte limit, without protocol or CTCP delimiters."); return true;
                }
                try
                {
                    const auto result = user->submit(conversation->server_, conversation->channel_, id, text);
                    submissionResponse(response, result.conflict_ ? 409 : result.submission_.state_ == Submission::Pending ? 202 : 200,
                        result.submission_, result.conflict_ ? "This submission ID already belongs to different text." : "");
                }
                catch(const std::exception &)
                {
                    submissionResponse(response, 503, std::nullopt, "The submission could not be reserved. Keep the draft and try again.");
                }
                return true;
            });
        server.registerResourceProcessor("/submission",
            [](HttpConnection &, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                {
                    submissionResponse(response, 401, std::nullopt, "Sign in to read a send result."); return true;
                }
                if(!onlyParameters(request.queries_, {"channel", "id"}) || request.queries_.count("id") != 1 ||
                    !Submission::validId(request.queries_.find("id")->second))
                {
                    submissionResponse(response, 400, std::nullopt, "Provide one submission ID."); return true;
                }
                auto user = Users::instance().user(context.userId());
                const auto conversation = resolveConversation(*user, request.queries_, response);
                if(!conversation) return true;
                try
                {
                    auto result = user->submission(conversation->server_.name_, conversation->channel_.channel_, request.queries_.find("id")->second);
                    submissionResponse(response, result ? 200 : 404, result, result ? "" : "Submission not found.");
                }
                catch(const std::exception &) { submissionResponse(response, 503, std::nullopt, "Send outcome unknown"); }
                return true;
            });
        server.registerResourceProcessor("/",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                    signInPage(response);
                else
                    channelHistory(context, request, response);
                return true;
            });

        server.registerResourceProcessor("/history",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::GET)) return true;
                UserContext context;
                if(!context.authorize(sessionKeyFromRequest(request)))
                    redirect(response, "/login");
                else
                    channelHistory(context, request, response);
                return true;
            });

        server.registerResourceProcessor("/login",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                if(request.method_ == HttpRequest::Method::GET)
                {
                    signInPage(response);
                    return true;
                }
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                if(!request.queries_.empty() || request.form_.size() != 2 ||
                    request.form_.count("user_id") != 1 || request.form_.count("password") != 1)
                {
                    webResponse(response, 400, "<p>Provide one user ID and password in the sign-in form.</p>");
                    return true;
                }
                const auto &userId = request.form_.find("user_id")->second;
                const auto &password = request.form_.find("password")->second;
                if(userId.empty() || password.empty() || userId.size() > 256 || password.size() > 4096)
                {
                    signInPage(response, 401, true);
                    return true;
                }
                UserContext context;
                if(!context.authorize(userId, password))
                {
                    signInPage(response, 401, true);
                    return true;
                }
                UserSessions::instance().remove(sessionKeyFromRequest(request));
                redirect(response, "/");
                response.headers_.emplace("Set-Cookie", std::string(SessionCookie) + "=" + context.sessionKey() +
                    "; Path=/; Secure; HttpOnly; SameSite=Strict");
                return true;
            });

        server.registerResourceProcessor("/logout",
            [](HttpConnection &conn, const HttpRequest &request, HttpResponse &response)
            {
                if(!allowMethod(request, response, HttpRequest::Method::POST)) return true;
                UserSessions::instance().remove(sessionKeyFromRequest(request));
                redirect(response, "/login");
                response.headers_.emplace("Set-Cookie", std::string(SessionCookie) +
                    "=; Path=/; Secure; HttpOnly; SameSite=Strict; Max-Age=0");
                return true;
            });
    }
}
