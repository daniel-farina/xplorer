const $ = (s) => document.querySelector(s);
const messagesEl = $('#messages');
const convList = $('#conv-list');
const input = $('#input');
const sendBtn = $('#send');
const modelSelect = $('#model-select');
const headerModelSelect = $('#header-model-select');

let conversations = [];
let activeId = null;
const streams = {};   // convId -> { aborter, running, reply, status, error }
const queues = {};    // convId -> [ {id, text} ]
let models = [];
let activeModel = getStoredModel();
let queueSeq = 0;
let convFilterQuery = '';

const convFilterInput = document.getElementById('conv-filter');
const stopBtn = document.getElementById('stop');

function chatConversations() {
  return conversations;  // include app-build conversations in the sidebar
}

async function api(path, opts = {}) {
  const r = await fetch(path, {
    headers: { 'Content-Type': 'application/json' },
    ...opts,
  });
  const data = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(data.error || r.statusText);
  return data;
}

// Shown in a chat with no messages. Each suggestion sends as-is.
const EMPTY_SUGGESTIONS = [
  {
    text: 'Summarize this page',
    icon: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M14 2H6a2 2 0 0 0-2 2v16a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V8z"/><polyline points="14 2 14 8 20 8"/><line x1="8" y1="13" x2="16" y2="13"/><line x1="8" y1="17" x2="13" y2="17"/></svg>',
  },
  {
    text: 'Organize my tabs',
    icon: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><rect x="3" y="3" width="7" height="7" rx="1.5"/><rect x="14" y="3" width="7" height="7" rx="1.5"/><rect x="3" y="14" width="7" height="7" rx="1.5"/><rect x="14" y="14" width="7" height="7" rx="1.5"/></svg>',
  },
  {
    text: 'Open tabs about today\'s top tech news',
    icon: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><circle cx="12" cy="12" r="9"/><path d="M3 12h18M12 3a14 14 0 0 1 0 18 14 14 0 0 1 0-18z"/></svg>',
  },
  {
    text: 'What can you do in Xplor?',
    icon: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M12 3l1.9 5.1L19 10l-5.1 1.9L12 17l-1.9-5.1L5 10l5.1-1.9z"/></svg>',
  },
];

function renderEmptyState() {
  const wrap = document.createElement('div');
  wrap.className = 'chat-empty';
  wrap.innerHTML =
    '<div class="chat-empty__badge" aria-hidden="true">' +
      '<svg viewBox="0 0 32 32" fill="none" stroke="currentColor" stroke-width="3.6" stroke-linecap="round"><path d="M9 9 L23 23 M23 9 L9 23"/></svg>' +
    '</div>' +
    '<p class="chat-empty__title">Ask Grok</p>' +
    '<p class="chat-empty__sub">Switch providers anytime — use local AI CLIs or cloud models.</p>' +
    '<div class="chat-provider-chips" aria-label="Quick switch AI provider"></div>' +
    '<div class="chat-empty__list"></div>';
  renderProviderChips(wrap.querySelector('.chat-provider-chips'));
  const list = wrap.querySelector('.chat-empty__list');
  for (const item of EMPTY_SUGGESTIONS) {
    const b = document.createElement('button');
    b.type = 'button';
    b.className = 'chat-empty__item';
    b.innerHTML = item.icon + '<span></span>';
    b.querySelector('span').textContent = item.text;
    b.addEventListener('click', () => {
      const input = document.getElementById('input');
      const form = document.getElementById('composer');
      if (!input || !form) return;
      input.value = item.text;
      form.requestSubmit();
    });
    list.appendChild(b);
  }
  messagesEl.appendChild(wrap);
  syncAssistantName();
}

function renderMessages(conv) {
  messagesEl.innerHTML = '';
  if (!conv || !(conv.messages || []).length) {
    renderEmptyState();
    if (!conv) return;
  }
  for (const m of conv.messages || []) {
    const div = document.createElement('div');
    div.className = `msg ${m.role}`;
    if (m.role === 'assistant') {
      div.innerHTML = renderMarkdown(m.content || '');
      div.classList.add('markdown');
      wireCodeCopyButtons(div);
      appendMsgMeta(div, m);
    } else {
      div.textContent = m.content || '';
      if (m.image) {
        const img = document.createElement('img');
        img.src = m.image;
        img.alt = 'captured tab';
        img.style.cssText = 'display:block;max-width:220px;max-height:160px;margin-top:6px;border-radius:8px;border:1px solid rgba(127,127,127,.3);';
        div.appendChild(img);
      }
    }
    messagesEl.appendChild(div);
  }
  appendTail(conv.id);
  messagesEl.scrollTop = messagesEl.scrollHeight;
}

async function deleteConversation(convId) {
  const r = await fetch(`/api/conversations/${encodeURIComponent(convId)}`, {
    method: 'DELETE',
  });
  const data = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(data.error || r.statusText);
}

async function renameConversation(conv, nextTitle) {
  const title = String(nextTitle || '').trim();
  if (!title || title === conv.title) return;
  const r = await fetch(`/api/conversations/${encodeURIComponent(conv.id)}/rename`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ title }),
  });
  const data = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(data.error || r.statusText);
  conv.title = data.title || title;
}

function filteredConversations() {
  const q = convFilterQuery.trim().toLowerCase();
  const list = chatConversations();
  if (!q) return list;
  return list.filter((c) => (c.title || 'Chat').toLowerCase().includes(q));
}

function renderConvList() {
  convList.innerHTML = '';
  const list = filteredConversations();
  if (!list.length && convFilterQuery.trim()) {
    const empty = document.createElement('li');
    empty.className = 'conv-empty';
    empty.textContent = 'No matching chats';
    convList.appendChild(empty);
    return;
  }
  for (const c of list) {
    const li = document.createElement('li');
    li.className = c.id === activeId ? 'active' : '';
    li.title = 'Double-click to rename';
    li.onclick = () => selectConv(c.id);

    const title = document.createElement('span');
    title.className = 'conv-title';
    title.textContent = c.title || 'Chat';
    if (c.kind === 'app') li.classList.add('conv-app');
    li.appendChild(title);
    if (c.kind === 'app') {
      const tag = document.createElement('span');
      tag.className = 'conv-app-tag';
      tag.textContent = 'App';
      tag.title = 'App build';
      li.appendChild(tag);
    }

    if (isRunning(c.id)) {
      const dot = document.createElement('button');
      dot.type = 'button';
      dot.className = 'conv-running';
      dot.title = 'Agent running — click to stop';
      dot.textContent = '●';
      dot.onclick = (e) => { e.stopPropagation(); stopChat(c.id); };
      li.appendChild(dot);
    } else if (queues[c.id] && queues[c.id].length) {
      const q = document.createElement('span');
      q.className = 'conv-queued';
      q.title = queues[c.id].length + ' queued';
      q.textContent = '⋯';
      li.appendChild(q);
    }

    const del = document.createElement('button');
    del.type = 'button';
    del.className = 'conv-delete';
    del.title = 'Delete conversation';
    del.setAttribute('aria-label', 'Delete conversation');
    del.textContent = '×';
    del.onclick = async (e) => {
      e.stopPropagation();
      // window.confirm/alert/prompt are suppressed in the side-panel WebContents,
      // so the old confirm() gate silently returned false and delete never ran.
      // Inline two-click confirm instead: first click arms (×→✓), second deletes.
      if (del.dataset.armed !== '1') {
        del.dataset.armed = '1';
        del.textContent = '✓';
        del.classList.add('confirm');
        del.title = 'Click again to delete';
        setTimeout(() => {
          if (del.dataset.armed === '1') {
            del.dataset.armed = '0';
            del.textContent = '×';
            del.classList.remove('confirm');
            del.title = 'Delete conversation';
          }
        }, 2500);
        return;
      }
      try {
        await deleteConversation(c.id);
        conversations = conversations.filter((x) => x.id !== c.id);
        if (activeId === c.id) {
          const next = chatConversations()[0];
          activeId = next?.id || null;
          if (!activeId) {
            await newChat();
            return;
          }
        }
        renderConvList();
        selectConv(activeId);
      } catch (err) {
        del.dataset.armed = '0';
        del.textContent = '×';
        del.classList.remove('confirm');
        console.error('delete failed:', err);
      }
    };
    li.appendChild(del);

    li.ondblclick = (e) => {
      e.preventDefault();
      e.stopPropagation();
      // window.prompt is suppressed in the side panel too — edit the title
      // inline instead (Enter saves, Esc cancels, blur saves).
      title.contentEditable = 'true';
      title.classList.add('editing');
      title.focus();
      const range = document.createRange();
      range.selectNodeContents(title);
      const sel = window.getSelection();
      sel.removeAllRanges();
      sel.addRange(range);
      let done = false;
      const finish = async (save) => {
        if (done) return;
        done = true;
        title.contentEditable = 'false';
        title.classList.remove('editing');
        const next = title.textContent.trim();
        if (save && next && next !== (c.title || 'Chat')) {
          try { await renameConversation(c, next); } catch (err) { console.error('rename failed:', err); }
        }
        renderConvList();
      };
      title.onkeydown = (ev) => {
        if (ev.key === 'Enter') { ev.preventDefault(); finish(true); }
        else if (ev.key === 'Escape') { ev.preventDefault(); finish(false); }
      };
      title.onblur = () => finish(true);
    };
    convList.appendChild(li);
  }
}

/** convId -> { id, label } for scheduled-task conversations. */
let scheduleByConv = {};
let scheduleJobsCache = null;
let scheduleJobsCacheAt = 0;
const SCHEDULE_CACHE_MS = 5000;

function rebuildScheduleByConv(jobs) {
  scheduleByConv = {};
  for (const job of jobs) {
    if (!job?.id) continue;
    const info = { id: job.id, label: job.label || job.id };
    const convIds = new Set();
    if (job.run?.target_conv_id) convIds.add(job.run.target_conv_id);
    if (Array.isArray(job.history)) {
      for (const h of job.history) {
        if (h?.conv_id) convIds.add(h.conv_id);
      }
    }
    for (const cid of convIds) scheduleByConv[cid] = info;
  }
}

async function fetchScheduleJobs() {
  const now = Date.now();
  if (scheduleJobsCache && now - scheduleJobsCacheAt < SCHEDULE_CACHE_MS) {
    return scheduleJobsCache;
  }
  try {
    const res = await fetch('/api/schedules');
    if (!res.ok) return scheduleJobsCache || [];
    const data = await res.json();
    scheduleJobsCache = data.jobs || [];
    scheduleJobsCacheAt = now;
    rebuildScheduleByConv(scheduleJobsCache);
    return scheduleJobsCache;
  } catch {
    return scheduleJobsCache || [];
  }
}

function getScheduleForConv(convId) {
  return convId ? scheduleByConv[convId] || null : null;
}

function syncScheduleUrlParam(info) {
  const params = new URLSearchParams(location.search);
  if (info?.id) {
    params.set('schedule', info.id);
    if (activeId) params.set('conv', activeId);
  } else {
    params.delete('schedule');
  }
  const qs = params.toString();
  history.replaceState(null, '', qs ? `?${qs}` : location.pathname);
}

function updateScheduleLink() {
  const link = document.getElementById('chat-schedule-link');
  if (!link) return;
  const info = getScheduleForConv(activeId);
  if (!info) {
    link.hidden = true;
    syncScheduleUrlParam(null);
    return;
  }
  link.hidden = false;
  link.href = '/schedules?id=' + encodeURIComponent(info.id);
  const label = (info.label || '').trim();
  link.textContent = label ? `${label} · Settings` : 'Task settings';
  link.title = 'Open scheduled task settings';
  syncScheduleUrlParam(info);
}

async function resolveScheduleForConv(convId, hintJobId) {
  if (!convId) return null;
  if (hintJobId) {
    scheduleByConv[convId] = scheduleByConv[convId] || { id: hintJobId, label: '' };
  }
  const jobs = await fetchScheduleJobs();
  if (hintJobId) {
    const job = jobs.find((j) => j.id === hintJobId);
    if (job) scheduleByConv[convId] = { id: job.id, label: job.label || job.id };
  }
  return getScheduleForConv(convId);
}

// A saved model can be one this sign-in cannot use (the OAuth proxy only
// offers a few). Fall back to the first listed model so the picker is never
// blank and the request goes to a model that exists.
function usableModel(id) {
  if (!models.length || models.some((m) => m.id === id)) return id;
  const stored = getStoredModel();
  return models.some((m) => m.id === stored) ? stored : models[0].id;
}

function syncAllModelSelects() {
  populateModelSelect(modelSelect, models, activeModel, { manage: true });
  populateModelSelect(headerModelSelect, models, activeModel, { manage: true });
  renderProviderChips(document.querySelector('.chat-provider-chips'));
}

function renderProviderChips(container) {
  if (!container) return;
  container.innerHTML = '';
  const picks = [];
  const seenCli = new Set();
  // One quick-switch chip per installed Local AI CLI (plus Grok / Claude).
  for (const m of models) {
    if (!isLocalCliModel(m.id)) continue;
    const cid = m.cli_id || cliIdFromModel(m.id);
    if (!cid || seenCli.has(cid)) continue;
    seenCli.add(cid);
    picks.push({
      id: 'cli:' + cid,
      cli_id: cid,
      label: m.provider_label || m.label || cid,
    });
  }
  const firstGrok = models.find((m) => modelProvider(m) === 'grok');
  const firstClaude = models.find((m) => modelProvider(m) === 'claude');
  if (firstClaude) picks.push({ id: firstClaude.id, label: 'Claude' });
  if (firstGrok) picks.push({ id: firstGrok.id, label: 'Grok' });
  if (picks.length < 2) return;
  const activeCliId = cliIdFromModel(activeModel);
  for (const m of picks.slice(0, 6)) {
    const chip = document.createElement('button');
    chip.type = 'button';
    const isActive = m.cli_id
      ? m.cli_id === activeCliId
      : (m.id === activeModel ||
         (m.label === 'Grok' && modelProvider({ id: activeModel }) === 'grok') ||
         (m.label === 'Claude' && modelProvider({ id: activeModel }) === 'claude'));
    chip.className = 'chat-provider-chip' + (isActive ? ' active' : '');
    chip.textContent = m.label || m.id;
    chip.title = `Switch chat to ${m.label || m.id}`;
    chip.addEventListener('click', () => switchActiveModel(m.id));
    container.appendChild(chip);
  }
}

async function switchActiveModel(next) {
  if (!next) return;
  if (next === '__manage_providers__') {
    if (modelSelect) modelSelect.value = activeModel;
    if (headerModelSelect) headerModelSelect.value = activeModel;
    openProviderSettings();
    return;
  }
  if (next === activeModel) return;
  activeModel = next;
  if (modelSelect) modelSelect.value = activeModel;
  if (headerModelSelect) headerModelSelect.value = activeModel;
  syncAssistantName();
  renderProviderChips(document.querySelector('.chat-provider-chips'));
  persistModel(activeModel);
  try {
    await saveSettings({ model: activeModel });
  } catch { /* local preference still applies */ }
  const cur = conversations.find((c) => c.id === activeId);
  if (cur && (cur.messages?.length || 0) > 0) {
    await newChat();
  }
  if (activeId) persistConvModel(activeId, activeModel);
}

// Header, input hint and empty state name the assistant behind the model.
function assistantNameForModel(model) {
  if (isLocalCliModel(model)) return modelLabel(model, models) || 'Local CLI';
  if (/^claude-/.test(model || '')) return 'Claude';
  return 'Grok';
}

function syncAssistantName() {
  const name = assistantNameForModel(activeModel);
  const title = document.getElementById('chat-title');
  if (title) {
    title.textContent = name;
    title.dataset.assistantTitle = '1';
  }
  if (modelSelect && modelSelect.value !== activeModel) modelSelect.value = activeModel;
  if (headerModelSelect && headerModelSelect.value !== activeModel) headerModelSelect.value = activeModel;
  if (input) input.placeholder = `Ask ${name} to browse, organize tabs…`;
  const empty = document.querySelector('.chat-empty__title');
  if (empty) empty.textContent = `Ask ${name}`;
}

function selectConv(id) {
  activeId = id;
  activeModel = usableModel(getConvModel(id));
  if (modelSelect) modelSelect.value = activeModel;
  if (headerModelSelect) headerModelSelect.value = activeModel;
  syncAssistantName();
  const conv = conversations.find((c) => c.id === id);
  renderConvList();
  renderMessages(conv);
  setComposerRunning();
  renderQueue();
  updateActiveBadge();
  updateScheduleLink();
  const hint = new URLSearchParams(location.search).get('schedule');
  resolveScheduleForConv(id, hint).then((info) => {
    if (activeId !== id) return;
    if (info) updateScheduleLink();
    const panel = document.getElementById('chat-info');
    if (panel && !panel.hidden) renderChatInfo();
  });
}

async function refresh() {
  const prev = conversations.slice();
  const data = await api('/api/conversations');
  conversations = data.conversations || [];
  syncRemoteRuns(prev);
  const chats = chatConversations();
  if (!activeId && chats.length) activeId = chats[0].id;
  if (activeId && !chats.some((c) => c.id === activeId)) {
    activeId = chats[0]?.id || null;
  }
  if (activeId) {
    const conv = conversations.find((c) => c.id === activeId);
    renderConvList();
    renderMessages(conv);
    setComposerRunning();
    updateActiveBadge();
    updateScheduleLink();
    fetchScheduleJobs().then(() => {
      if (conversations.some((c) => c.id === activeId)) updateScheduleLink();
    });
    startRemotePoll();
  } else {
    renderConvList();
    selectConv(activeId);
    startRemotePoll();
  }
}

// Targeted title-sync: pull fresh conversation metadata and copy over any
// changed titles in place (e.g. the server's async LLM-generated topic title).
// Deliberately does NOT replace the `conversations` array — that would disturb
// live message streams — it only patches the `title` field of existing entries.
async function syncConvTitles() {
  try {
    const data = await api('/api/conversations');
    const byId = new Map((data.conversations || []).map((c) => [c.id, c]));
    let changed = false;
    for (const c of conversations) {
      const f = byId.get(c.id);
      if (f && f.title && f.title !== c.title) { c.title = f.title; changed = true; }
    }
    if (changed) renderConvList();
  } catch {}
}

let remotePollTimer = null;

function anyRemoteRun() {
  return conversations.some((c) => c.running);
}

function stopRemotePoll() {
  if (remotePollTimer) {
    clearInterval(remotePollTimer);
    remotePollTimer = null;
  }
}

function startRemotePoll() {
  stopRemotePoll();
  if (!anyRemoteRun()) return;
  remotePollTimer = setInterval(() => {
    refresh().catch((e) => console.error('remote poll failed:', e));
  }, 2000);
}

async function newChat() {
  const conv = await api('/api/conversations', { method: 'POST', body: '{}' });
  conversations.unshift(conv);
  activeId = conv.id;
  renderConvList();
  renderMessages(conv);
  input.focus();
}

// (setStreamingUi replaced by setComposerRunning, defined below)

function appendStatusLine(container, text) {
  const line = document.createElement('div');
  line.className = 'stream-status-line';
  line.textContent = text;
  container.appendChild(line);
  while (container.children.length > 6) {
    container.firstChild.remove();
  }
  messagesEl.scrollTop = messagesEl.scrollHeight;
}

const currentConv = () => conversations.find((c) => c.id === activeId);
function isRunning(convId) {
  if (streams[convId] && streams[convId].running) return true;
  const conv = conversations.find((c) => c.id === convId);
  return !!(conv && conv.running);
}
function activeRunCount() {
  const ids = new Set();
  for (const c of conversations) {
    if (c.running) ids.add(c.id);
  }
  for (const [id, st] of Object.entries(streams)) {
    if (st.running) ids.add(id);
  }
  return ids.size;
}

function syncRemoteRuns(prevConvs) {
  const prevById = new Map((prevConvs || []).map((c) => [c.id, c]));
  for (const c of conversations) {
    const wasRunning = prevById.get(c.id)?.running;
    if (c.running && !streams[c.id]?.running) {
      streams[c.id] = {
        running: true,
        remote: true,
        reply: '',
        status: 'Agent is working…',
      };
    } else if (!c.running && streams[c.id]?.remote) {
      delete streams[c.id];
    } else if (c.running && streams[c.id]?.remote && wasRunning) {
      // Still running — keep tail visible.
    }
  }
}

function updateActiveBadge() {
  const el = document.getElementById('active-count');
  if (!el) return;
  const n = activeRunCount();
  el.textContent = n ? String(n) : '';
  el.hidden = !n;
  el.title = n ? (n + ' chat' + (n > 1 ? 's' : '') + ' running') : '';
}

// Send stays enabled (a 2nd message queues); Stop shows when the ACTIVE chat runs.
function setComposerRunning() {
  if (sendBtn) sendBtn.disabled = false;
  if (stopBtn) stopBtn.hidden = !isRunning(activeId);
}

// ---- Stall watchdog: when the Grok backend is unavailable (e.g. an xAI 503
// outage) the grok process retries silently and the stream emits NOTHING — the
// UI would show "Grok is thinking…" forever. Every stream stamps lastEventAt on
// each event; if a running stream goes 6 minutes with no events at all, abort
// it (the abort path kills the server-side process via /stop) and show a clear
// retryable error instead of an infinite spinner.
const STALL_MS = 6 * 60 * 1000;

// ---- Friendly errors: the grok CLI surfaces raw internals like
//   'Internal error: "image transcription failed: image describe call failed:
//    API error (status 402 Payment Required): Grok Build usage balance exhausted"'
// which mean nothing to a user. Map the known account-side failures (quota
// exhausted, auth expired) to something actionable; pass everything else
// through untouched so real bugs stay debuggable.
function friendlyGrokError(raw) {
  const msg = raw || '';
  if (/\b402\b|Payment Required|balance exhausted|usage balance|quota exceeded/i.test(msg)) {
    return 'Your plan’s Grok CLI usage allowance is used up, so Grok can’t answer ' +
           'here right now (grok.com chat may still work). It refills on your plan’s ' +
           'cycle — check usage at grok.com, then try again.';
  }
  if (/AuthorizationRequired|Unauthorized \(401\)|expired credentials|not logged in|no auth context/i.test(msg)) {
    return 'Grok needs you to sign in again.';
  }
  // Retired / mistyped model ids used to surface as a login prompt. Call that out.
  if (/unknown model id|Couldn't set model/i.test(msg)) {
    return 'That Grok model isn’t available on your CLI anymore. Pick another ' +
           'model in the sidebar (e.g. Composer or grok-4.5) and try again.';
  }
  return msg;
}

// In-browser OAuth (same idea as AskHere / Xnative): POST /api/grok/login
// starts `grok login --oauth`, opens auth.x.ai in a tab, and we poll until
// the CLI finishes the loopback callback.
async function startGrokBrowserLogin(statusEl) {
  const setStatus = (text, isErr) => {
    if (!statusEl) return;
    statusEl.className = 'auth-login-status' + (isErr ? ' err' : '');
    statusEl.textContent = text || '';
  };
  try {
    setStatus('Opening browser for sign-in…');
    const start = await fetch('/api/grok/login', { method: 'POST', cache: 'no-store' });
    if (!start.ok) throw new Error('login endpoint unavailable');
    let st = await start.json();
    if (st.url) {
      // Backend also opens a tab; keep a fallback in case the UI is elsewhere.
      try { window.open(st.url, '_blank', 'noopener'); } catch (_) { /* ignore */ }
    }
    const deadline = Date.now() + 10 * 60 * 1000;
    while (Date.now() < deadline) {
      if (st.ok || st.logged_in) {
        setStatus('Signed in ✓');
        return true;
      }
      if (st.done && !st.ok) {
        setStatus(st.error || 'Sign-in did not complete.', true);
        return false;
      }
      if (st.message) setStatus(st.message);
      await new Promise((r) => setTimeout(r, 1200));
      const poll = await fetch('/api/grok/login', { cache: 'no-store' });
      if (!poll.ok) throw new Error('login status unavailable');
      st = await poll.json();
    }
    setStatus('Sign-in timed out. Try again.', true);
    return false;
  } catch (e) {
    setStatus((e && e.message) || 'Could not start sign-in.', true);
    return false;
  }
}
setInterval(() => {
  const now = Date.now();
  for (const [convId, st] of Object.entries(streams)) {
    if (!st.running || st.remote || !st.lastEventAt) continue;
    if (now - st.lastEventAt > STALL_MS) {
      st.stalled = true;
      if (st.aborter) st.aborter.abort();
      api('/api/conversations/' + convId + '/stop', { method: 'POST' }).catch(() => {});
    }
  }
}, 30000);

// Kill an agent: abort the UI stream AND terminate the grok process on the gateway.
async function stopChat(convId) {
  const st = streams[convId];
  if (st && st.aborter) st.aborter.abort();
  try { await api('/api/conversations/' + convId + '/stop', { method: 'POST' }); } catch (e) { /* best effort */ }
  if (st?.remote) delete streams[convId];
  await refresh();
  startRemotePoll();
}

function appendError(convId) {
  const st = streams[convId];
  if (!st || !st.error) return;
  const box = document.createElement('div');
  box.className = 'msg assistant thinking error';
  const errText = document.createElement('div');
  if (st.error.needsLogin) {
    errText.className = 'auth-expired';
    errText.innerHTML = '<b>Sign in to Grok to continue.</b>';
  } else {
    errText.textContent = 'Error: ' + (st.error.msg || '');
  }
  box.appendChild(errText);

  const actions = document.createElement('div');
  actions.className = 'auth-actions';

  if (st.error.needsLogin) {
    const loginBtn = document.createElement('button');
    loginBtn.type = 'button';
    loginBtn.className = 'retry-btn login-btn';
    loginBtn.textContent = 'Sign in';
    const statusEl = document.createElement('div');
    statusEl.className = 'auth-login-status';
    loginBtn.onclick = async () => {
      loginBtn.disabled = true;
      const ok = await startGrokBrowserLogin(statusEl);
      loginBtn.disabled = false;
      if (ok) {
        // Auto-retry the failed message once signed in.
        const text = st.error.text;
        delete streams[convId];
        renderMessages(currentConv());
        sendMessage(text, { retry: true, convId });
      }
    };
    actions.appendChild(loginBtn);
    box.appendChild(statusEl);
  }

  const retryBtn = document.createElement('button');
  retryBtn.type = 'button';
  retryBtn.className = 'retry-btn';
  retryBtn.textContent = 'Retry';
  const text = st.error.text;
  retryBtn.onclick = () => { delete streams[convId]; renderMessages(currentConv()); sendMessage(text, { retry: true, convId }); };
  actions.appendChild(retryBtn);

  // Offer one-click fallback to available local AI CLIs when the active
  // provider fails (e.g. Grok 402 quota exhausted or auth error).
  const failedCli = cliIdFromModel(st.model);
  const seenAltCli = new Set(failedCli ? [failedCli] : []);
  const alts = [];
  for (const m of models) {
    if (!isLocalCliModel(m.id)) continue;
    const cid = m.cli_id || cliIdFromModel(m.id);
    if (!cid || seenAltCli.has(cid)) continue;
    seenAltCli.add(cid);
    alts.push({ id: 'cli:' + cid, label: m.provider_label || m.label || cid });
    if (alts.length >= 2) break;
  }
  for (const alt of alts) {
    const altBtn = document.createElement('button');
    altBtn.type = 'button';
    altBtn.className = 'retry-btn alt-provider-btn';
    altBtn.textContent = `Try ${alt.label}`;
    altBtn.onclick = () => {
      activeModel = alt.id;
      persistModel(activeModel);
      persistConvModel(convId, activeModel);
      saveSettings({ model: activeModel }).catch(() => {});
      syncAssistantName();
      delete streams[convId];
      renderMessages(currentConv());
      sendMessage(text, { retry: true, convId });
    };
    actions.appendChild(altBtn);
  }
  box.appendChild(actions);
  messagesEl.appendChild(box);
}

// Streaming/error tail for a conversation (only painted when it is active).
function appendTail(convId) {
  const st = streams[convId];
  if (!st) return;
  if (st.running) {
    const live = document.createElement('div');
    live.className = 'msg assistant streaming markdown';
    if (st.reply) { live.innerHTML = renderMarkdown(st.reply); wireCodeCopyButtons(live); } else { live.hidden = true; }
    messagesEl.appendChild(live);
    const think = document.createElement('div');
    think.className = 'msg assistant thinking';
    const panel = document.createElement('details');
    panel.className = 'thinking-panel';
    panel.open = true;
    const sum = document.createElement('summary');
    sum.textContent = '✦ Thinking';
    panel.appendChild(sum);
    const tt = document.createElement('div');
    tt.className = 'thinking-text';
    tt.textContent = st.thinking || '';
    panel.appendChild(tt);
    if (!st.thinking) panel.hidden = true;
    think.appendChild(panel);
    const s = document.createElement('div');
    s.className = 'stream-status';
    s.textContent = st.status || `${assistantNameForModel(st.model || activeModel)} is thinking…`;
    think.appendChild(s);
    messagesEl.appendChild(think);
  } else if (st.error) {
    appendError(convId);
  }
}

// Incremental update of the active tail during streaming (no full re-render).
function updateTail(convId) {
  if (convId !== activeId) return;
  const st = streams[convId];
  if (!st || !st.running) return;
  const live = messagesEl.querySelector('.msg.assistant.streaming');
  const think = messagesEl.querySelector('.msg.assistant.thinking');
  if (!live || !think) { renderMessages(currentConv()); return; }
  if (st.reply) { live.hidden = false; live.innerHTML = renderMarkdown(st.reply); wireCodeCopyButtons(live); }
  const panel = think.querySelector('.thinking-panel');
  const tt = think.querySelector('.thinking-text');
  if (panel && tt) {
    if (st.thinking) { panel.hidden = false; tt.textContent = st.thinking; tt.scrollTop = tt.scrollHeight; }
    else { panel.hidden = true; }
  }
  const s = think.querySelector('.stream-status');
  if (s) s.textContent = st.status || `${assistantNameForModel(st.model || activeModel)} is thinking…`;
  messagesEl.scrollTop = messagesEl.scrollHeight;
}

// Each conversation streams independently — switching/closing never interrupts it.
// "Build me a todo app", "make a snake game"... The sidebar chat runs on the
// Grok sign-in proxy, which has no file tools, so it could only paste HTML.
// Hand these to Grok Build instead: a real app folder built by the agent.
const CREATE_VERB = /\b(build|create|make|generate|code|write|scaffold|spin up)\b/i;
const APP_NOUN = /\b(app|apps|application|web ?app|website|site|landing page|game|dashboard|tool|widget|extension|prototype|tracker|calculator|clone)\b/i;
function wantsCreateApp(text) {
  if (!CREATE_VERB.test(text) || !APP_NOUN.test(text)) return false;
  // Questions about an app or this page are chat, not a build.
  if (/\b(this page|this site|this app|how (do|does|to)|what is|explain|summari[sz]e)\b/i.test(text)) return false;
  return true;
}

async function startAppFromChat(text, fromConvId) {
  if (fromConvId === activeId) input.value = '';
  let app;
  try {
    const r = await fetch('/api/apps', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ prompt: text }),
    });
    const data = await r.json().catch(() => ({}));
    if (!r.ok || !data.app?.id) throw new Error(data.error || r.statusText);
    app = data.app;
  } catch (e) {
    input.value = text;
    alertInline(`Could not create the app: ${e.message}`);
    return;
  }
  await refresh();
  if (app.conversation_id) selectConv(app.conversation_id);
  // Live preview in a tab. The build streams here in the panel.
  fetch('/api/tabs/open-local', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ path: `/app?id=${encodeURIComponent(app.id)}&nochat=1` }),
  }).catch(() => {});
  if (app.conversation_id) sendMessage(text, { convId: app.conversation_id });
}

function alertInline(message) {
  const div = document.createElement('div');
  div.className = 'msg assistant';
  div.textContent = message;
  messagesEl.appendChild(div);
  messagesEl.scrollTop = messagesEl.scrollHeight;
}

async function sendMessage(text, { retry = false, convId = activeId } = {}) {
  text = (text || '').trim();
  if (!text || !convId) return;
  const conv = conversations.find((c) => c.id === convId);
  if (!conv) return;

  const model = getConvModel(convId) || activeModel;
  const needsGrokGate = !isLocalCliModel(model) && !/^claude-/.test(model || '');

  if (!retry && conv.kind !== 'app' && wantsCreateApp(text)) {
    if (needsGrokGate && !(await ensureGrokReady())) return;
    return startAppFromChat(text, convId);
  }
  if (isRunning(convId)) { enqueueMessage(convId, text); if (convId === activeId) input.value = ''; return; }
  if (needsGrokGate && !(await ensureGrokReady())) return;

  persistConvModel(convId, model);

  if (!retry) {
    conv.messages = conv.messages || [];
    conv.messages.push({ role: 'user', content: text });
    if (convId === activeId) input.value = '';
  }

  const assistantName = assistantNameForModel(model);
  const st = { aborter: new AbortController(), running: true, reply: '', status: `${assistantName} is thinking…`, thinking: '', error: null, model, lastEventAt: Date.now() };
  streams[convId] = st;
  if (convId === activeId) { renderMessages(conv); setComposerRunning(); }
  updateActiveBadge();
  renderConvList();

  let reply = '';
  try {
    const appBuild = conv.kind === 'app' && conv.app_id;
    const url = appBuild
      ? '/api/apps/' + conv.app_id + '/build/stream'
      : '/api/conversations/' + convId + '/message/stream';
    const reqBody = appBuild
      ? (isLocalCliModel(model) ? { message: text, model } : { message: text })
      : { message: text, model };
    const res = await fetch(url, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(reqBody),
      signal: st.aborter.signal,
    });
    if (!res.ok) { const err = await res.json().catch(() => ({})); throw new Error(err.error || res.statusText); }
    const reader = res.body.getReader();
    const decoder = new TextDecoder();
    let buffer = '';
    let thoughtBuf = '';
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      buffer += decoder.decode(value, { stream: true });
      let idx;
      while ((idx = buffer.indexOf('\n')) >= 0) {
        const line = buffer.slice(0, idx).trim();
        buffer = buffer.slice(idx + 1);
        if (!line) continue;
        const evt = parseStreamLine(line);
        if (!evt) continue;
        st.lastEventAt = Date.now();
        if (evt.type === 'thought') {
          st.thinking += evt.data || '';
          updateTail(convId);
        } else if (evt.type === 'tool' || evt.type === 'tool_use') {
          const name = evt.name || evt.tool || evt.data || 'tool';
          st.status = 'Using ' + name + '…';
          updateTail(convId);
        } else if (evt.type === 'text') {
          reply += evt.data || '';
          st.reply = reply;
          updateTail(convId);
        } else if (evt.type === 'result') {
          if (evt.reply) { reply = evt.reply; st.reply = reply; }
          if (evt.sessionId) conv.session_id = evt.sessionId;
        } else if (evt.type === 'error') {
          throw new Error(evt.message || evt.error || 'chat failed');
        }
      }
    }
    if (reply.trim()) { conv.messages.push({ role: 'assistant', content: reply, model }); delete streams[convId]; }
    else { throw new Error(`empty response from ${assistantName}`); }
  } catch (e) {
    if (e.name === 'AbortError' && st.stalled) {
      st.error = { msg: `No response from ${assistantName} for 6 minutes — the provider may be temporarily unavailable. Try again in a bit.`, text };
    } else if (e.name === 'AbortError') {
      if (reply.trim()) conv.messages.push({ role: 'assistant', content: reply.trim() + '\n\n_(stopped)_', model });
      delete streams[convId];
    } else {
      const msg = e.message || '';
      // Only real auth failures. Do NOT treat "unknown model id" / quota (402) as
      // login — those were misclassified and made Sign-in look broken after OAuth.
      const needsLogin = /AuthorizationRequired|Unauthorized \(401\)|expired credentials|no auth context|PermissionDenied|not logged in|not authenticated/i.test(msg) &&
        !/unknown model id|Couldn't set model|402|Payment Required|balance exhausted/i.test(msg);
      st.error = { msg: friendlyGrokError(msg), needsLogin, text };
    }
  } finally {
    if (streams[convId]) streams[convId].running = false;
    updateActiveBadge();
    renderConvList();
    if (convId === activeId) { renderMessages(currentConv()); setComposerRunning(); input.focus(); }
    // For a brand-new chat, the server upgrades the title asynchronously (an
    // LLM-generated topic). Poll a few times to pick it up without disturbing
    // the live `conversations` array / streams.
    if ((conv.title || '') === 'New chat' || (conv.messages?.length || 0) <= 2) {
      syncConvTitles();
      setTimeout(syncConvTitles, 4000);
      setTimeout(syncConvTitles, 12000);
    }
    drainQueue(convId);
  }
}

// Strip the trailing ```json {...} block the mode=images system prompt appends —
// the prose answer above it is what we show; the raw JSON only bloats + (as one
// long line in a code block) blows out the panel width.
function stripJsonBlock(s) {
  const cut = (s || '').split(/```json/i)[0].trim();
  return cut || (s || '').trim();
}

// Persist an image-search message server-side so the chat survives a
// refresh/remote-poll — /api/search/stream doesn't write to the conversation.
async function persistImageMsg(convId, role, content, image, model) {
  const body = { role, content };
  if (image) body.image = image;
  if (model) body.model = model;
  const payload = JSON.stringify(body);
  // Retry a couple of times — under a burst (several image searches at once) a
  // connection can be dropped, and a lost append means the chat vanishes on the
  // next refresh.
  for (let attempt = 0; attempt < 3; attempt++) {
    try {
      await api('/api/conversations/' + convId + '/append', { method: 'POST', body: payload });
      return;
    } catch (e) {
      await new Promise((r) => setTimeout(r, 250 * (attempt + 1)));
    }
  }
}

// Shrink a captured image to a small thumbnail (persisted with the user message
// so the chat doesn't carry megabytes of base64 in the session store).
function downscaleDataUrl(dataUrl, max = 240) {
  return new Promise((resolve) => {
    try {
      const img = new Image();
      img.onload = () => {
        const s = Math.min(1, max / Math.max(img.width, img.height));
        const w = Math.max(1, Math.round(img.width * s));
        const h = Math.max(1, Math.round(img.height * s));
        const c = document.createElement('canvas'); c.width = w; c.height = h;
        c.getContext('2d').drawImage(img, 0, 0, w, h);
        try { resolve(c.toDataURL('image/jpeg', 0.7)); } catch { resolve(dataUrl); }
      };
      img.onerror = () => resolve(dataUrl);
      img.src = dataUrl;
    } catch { resolve(dataUrl); }
  });
}

// ---- Grok image search: capture the current tab, stream a Grok vision answer.
// No rebuild — reuses POST /api/screenshot + POST /api/search/stream (mode=images)
// forced onto grok-composer-2.5-fast (the only vision-capable model). The query is
// phrased to answer directly from the image, sidestepping the mode=images system
// prompt's "web search for similar images" instruction that grok-composer can't do.
async function runImageSearch(shot) {
  if (!shot || !shot.image) return;
  if (!(await ensureGrokReady())) return;
  // Image search always opens a FRESH chat — never hijack the current one.
  const conv = await api('/api/conversations', { method: 'POST', body: '{}' });
  conversations.unshift(conv);
  const convId = conv.id;
  activeId = convId;
  conv.messages = conv.messages || [];

  const st = { aborter: new AbortController(), running: true, reply: '', status: 'Grok is looking at the image…', thinking: '', error: null, model: 'grok-composer-2.5-fast', lastEventAt: Date.now() };
  streams[convId] = st;
  renderConvList();
  if (convId === activeId) { renderMessages(conv); setComposerRunning(); }
  updateActiveBadge();

  // Oversized bodies (>~2MB base64) are dropped at the gateway's receive buffer
  // (connection reset, no clean error), so shrink big captures client-side first.
  if (shot.image.length > 1800000) {
    const scaled = await downscaleDataUrl(
      'data:' + (shot.mime_type || 'image/png') + ';base64,' + shot.image, 1600);
    const m = /^data:([^;]+);base64,(.*)$/.exec(scaled);
    if (m && m[2].length < shot.image.length) { shot = { ...shot, image: m[2], mime_type: m[1] }; }
  }

  const userContent = '\u{1F5BC}\u{FE0F} Search this selection with Grok';
  const thumb = await downscaleDataUrl(
    'data:' + (shot.mime_type || 'image/png') + ';base64,' + shot.image);
  conv.messages.push({ role: 'user', content: userContent, image: thumb });
  persistImageMsg(convId, 'user', userContent, thumb);  // persist so it survives refresh
  st.status = 'Grok is looking at the image…';
  if (convId === activeId) renderMessages(conv);

  let reply = '';
  try {
    const res = await fetch('/api/search/stream', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        mode: 'images',
        image: shot.image,
        image_mime: shot.mime_type || 'image/png',
        model: 'grok-composer-2.5-fast',
        query: 'Describe exactly what is visible in this image: identify the main subject or content and any notable text or UI, then add any useful context. Answer directly from the image; do not call any tools or web search. Reply in plain prose — do NOT output JSON.',
      }),
      signal: st.aborter.signal,
    });
    if (!res.ok) { const err = await res.json().catch(() => ({})); throw new Error(err.error || res.statusText); }
    const reader = res.body.getReader();
    const decoder = new TextDecoder();
    let buffer = '';
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      buffer += decoder.decode(value, { stream: true });
      let idx;
      while ((idx = buffer.indexOf('\n')) >= 0) {
        const line = buffer.slice(0, idx).trim();
        buffer = buffer.slice(idx + 1);
        if (!line) continue;
        const evt = parseStreamLine(line);
        if (!evt) continue;
        st.lastEventAt = Date.now();
        if (evt.type === 'thought') { st.thinking += evt.data || ''; updateTail(convId); }
        else if (evt.type === 'tool' || evt.type === 'tool_use') { st.status = 'Using ' + (evt.name || evt.tool || 'tool') + '…'; updateTail(convId); }
        else if (evt.type === 'text') { reply += evt.data || ''; st.reply = reply; updateTail(convId); }
        else if (evt.type === 'result') { if (evt.reply) { reply = evt.reply; st.reply = reply; } }
        else if (evt.type === 'error') { throw new Error(evt.message || evt.error || 'image search failed'); }
      }
    }
    const clean = stripJsonBlock(reply);
    if (clean.trim()) {
      conv.messages.push({ role: 'assistant', content: clean, model: st.model });
      persistImageMsg(convId, 'assistant', clean, null, st.model);
      delete streams[convId];
    } else { throw new Error('empty response from Grok'); }
  } catch (e) {
    if (e.name === 'AbortError' && st.stalled) {
      st.error = { msg: 'No response from Grok for 6 minutes — the Grok service may be temporarily unavailable. Try again in a bit.', text: '' };
    } else if (e.name === 'AbortError') {
      if (reply.trim()) conv.messages.push({ role: 'assistant', content: stripJsonBlock(reply) + '\n\n_(stopped)_', model: st.model });
      delete streams[convId];
    } else {
      st.error = { msg: friendlyGrokError(e.message) || 'image search failed', text: '' };
    }
  } finally {
    if (streams[convId]) streams[convId].running = false;
    updateActiveBadge(); renderConvList();
    if (convId === activeId) { renderMessages(currentConv()); setComposerRunning(); }
  }
}

// ---- Xplorer: message queue + per-chat info panel -------------------------
function enqueueMessage(convId, text) {
  const t = (text || '').trim();
  if (!t) return;
  (queues[convId] = queues[convId] || []).push({ id: ++queueSeq, text: t });
  if (convId === activeId) renderQueue();
  renderConvList();
}

function drainQueue(convId) {
  if (isRunning(convId)) return;
  const q = queues[convId];
  if (!q || !q.length) return;
  const next = q.shift();
  if (convId === activeId) renderQueue();
  renderConvList();
  if (next) sendMessage(next.text, { convId });
}

function cancelQueued(id) {
  const q = queues[activeId];
  if (!q) return;
  queues[activeId] = q.filter((m) => m.id !== id);
  renderQueue();
  renderConvList();
}

function interruptWith(id) {
  const q = queues[activeId];
  if (!q) return;
  const item = q.find((m) => m.id === id);
  if (!item) return;
  queues[activeId] = q.filter((m) => m.id !== id);
  queues[activeId].unshift(item);
  renderQueue();
  if (isRunning(activeId)) stopChat(activeId);  // finally -> drainQueue sends it next
  else drainQueue(activeId);
}

function renderQueue() {
  const el = document.getElementById('msg-queue');
  if (!el) return;
  el.innerHTML = '';
  const q = queues[activeId] || [];
  if (!q.length) { el.hidden = true; return; }
  el.hidden = false;
  for (const item of q) {
    const chip = document.createElement('div');
    chip.className = 'queue-chip';
    chip.title = item.text;
    const txt = document.createElement('span');
    txt.className = 'queue-text';
    txt.textContent = item.text;
    const send = document.createElement('button');
    send.type = 'button';
    send.className = 'queue-send';
    send.title = 'Send now (interrupt current)';
    send.textContent = '↩';
    send.addEventListener('click', () => interruptWith(item.id));
    const del = document.createElement('button');
    del.type = 'button';
    del.className = 'queue-del';
    del.title = 'Remove from queue';
    del.textContent = '×';
    del.addEventListener('click', () => cancelQueued(item.id));
    chip.append(txt, send, del);
    el.appendChild(chip);
  }
}

function appendMsgMeta(div, m) {
  const meta = document.createElement('div');
  meta.className = 'msg-meta';
  if (m.model) {
    const badge = document.createElement('span');
    badge.className = 'msg-model';
    badge.textContent = modelLabel(m.model, models);
    meta.appendChild(badge);
  }
  const copy = document.createElement('button');
  copy.type = 'button';
  copy.className = 'msg-copy';
  copy.textContent = 'Copy';
  copy.title = 'Copy response';
  copy.addEventListener('click', () => {
    navigator.clipboard?.writeText(m.content || '');
    copy.textContent = 'Copied ✓';
    setTimeout(() => { copy.textContent = 'Copy'; }, 1200);
  });
  meta.appendChild(copy);
  div.appendChild(meta);
}

function renderChatInfo() {
  const el = document.getElementById('chat-info');
  if (!el) return;
  el.innerHTML = '';

  const account = document.createElement('div');
  account.className = 'info-account';
  const who = document.createElement('p');
  who.className = 'info-signed';
  who.textContent = 'Checking sign-in…';
  account.appendChild(who);
  el.appendChild(account);
  fetch('/api/grok/login', { cache: 'no-store' })
    .then((r) => r.json())
    .then((st) => {
      const signed = st.logged_in === true || st.has_token === true;
      who.textContent = signed
        ? (st.account ? `Signed in as ${st.account}` : 'Signed in to Grok')
        : 'Not signed in';
      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'info-copy';
      btn.textContent = signed ? 'Sign out' : 'Sign in';
      btn.addEventListener('click', async () => {
        btn.disabled = true;
        if (signed) {
          who.textContent = 'Signing out…';
          try {
            const res = await fetch('/api/grok/logout', { method: 'POST', cache: 'no-store' });
            if (!res.ok) throw new Error('Could not sign out.');
          } catch (e) {
            who.textContent = e.message || 'Could not sign out.';
            btn.disabled = false;
            return;
          }
        } else {
          await startGrokBrowserLogin(who);
        }
        btn.disabled = false;
        renderChatInfo();
      });
      account.appendChild(btn);
    })
    .catch(() => { who.textContent = 'Not signed in'; });

  const conv = conversations.find((c) => c.id === activeId);
  if (conv) {
    const rows = [['Model', modelLabel(getConvModel(conv.id), models)]];
    const sched = getScheduleForConv(conv.id);
    if (sched) rows.push(['Scheduled', sched.label || 'Task']);
    const dl = document.createElement('dl');
    dl.className = 'info-grid';
    for (const [k, v] of rows) {
      const dt = document.createElement('dt'); dt.textContent = k;
      const dd = document.createElement('dd'); dd.textContent = v;
      dl.append(dt, dd);
    }
    el.appendChild(dl);
    if (sched) {
      const taskLink = document.createElement('a');
      taskLink.className = 'info-settings-link';
      taskLink.href = '/schedules?id=' + encodeURIComponent(sched.id);
      taskLink.textContent = 'Edit this task →';
      el.appendChild(taskLink);
    }
  }

  // The side panel blocks target=_blank, so this stays in the panel.
  const settingsLink = document.createElement('button');
  settingsLink.type = 'button';
  settingsLink.className = 'info-settings-link';
  settingsLink.textContent = 'Settings →';
  settingsLink.addEventListener('click', () => {
    window.location.assign(location.origin + '/settings');
  });
  el.appendChild(settingsLink);
}

(function wireChatInfo() {
  const btn = document.getElementById('chat-info-btn');
  const panel = document.getElementById('chat-info');
  if (!btn || !panel) return;
  btn.addEventListener('click', () => {
    const show = panel.hidden;
    if (show) renderChatInfo();
    panel.hidden = !show;
    btn.setAttribute('aria-expanded', show ? 'true' : 'false');
  });
})();
// ---------------------------------------------------------------------------

$('#composer').onsubmit = (e) => {
  e.preventDefault();
  sendMessage(input.value);
};

$('#new-chat').onclick = newChat;
document.getElementById('img-search')?.addEventListener('click', () => {
  // Trigger the same native region drag-select as the Lens menu — the user drags
  // an area on the page; the selection lands in the one-shot pending image, which
  // checkPendingImageSearch() polls up (no panel reload, so running searches
  // keep streaming).
  api('/api/region-search', { method: 'POST', body: '{}' }).catch(() => {});
});

stopBtn?.addEventListener('click', () => {
  if (activeId) stopChat(activeId);
});

input.addEventListener('keydown', (e) => {
  if (e.key === 'Enter' && !e.shiftKey) {
    e.preventDefault();
    sendMessage(input.value);
  }
});

// Response-settings gear: effort + max turns, persisted via /api/settings.
(function setupEffortGear() {
  const gear = $('#effort-gear');
  const pop = $('#effort-popover');
  const effortSel = $('#effort-select');
  const maxturns = $('#maxturns-input');
  if (!gear || !pop) return;
  gear.addEventListener('click', (e) => { e.stopPropagation(); pop.hidden = !pop.hidden; });
  document.addEventListener('click', (e) => {
    if (!pop.hidden && !pop.contains(e.target) && !gear.contains(e.target)) pop.hidden = true;
  });
  const save = async () => {
    const body = {};
    if (effortSel) body.effort = effortSel.value;
    if (maxturns && maxturns.value) {
      let n = parseInt(maxturns.value, 10);
      if (!Number.isFinite(n)) n = 50;
      n = Math.min(200, Math.max(1, n));
      maxturns.value = String(n);
      body.max_turns = n;
    }
    try { await saveSettings(body); } catch { /* local-only */ }
  };
  effortSel?.addEventListener('change', save);
  maxturns?.addEventListener('change', save);
  fetchSettings().then((s) => {
    if (s && s.effort && effortSel) effortSel.value = s.effort;
    if (s && s.max_turns && maxturns) maxturns.value = s.max_turns;
  }).catch(() => {});
})();

async function initModels() {
  try {
    const settings = await fetchSettings();
    if (settings.model) {
      activeModel = settings.model;
      persistModel(activeModel);
    }
  } catch { /* use localStorage fallback */ }
  models = visibleModels(await fetchModels());
  // Never clobber a remembered choice: only re-pick when the list is non-empty
  // and the saved model truly isn't in it — and even then prefer the stored
  // model over models[0] (which is composer-fast and would silently reset it).
  activeModel = usableModel(activeModel);
  syncAllModelSelects();
  syncAssistantName();
}

modelSelect?.addEventListener('change', () => switchActiveModel(modelSelect.value));
headerModelSelect?.addEventListener('change', () => switchActiveModel(headerModelSelect.value));

convFilterInput?.addEventListener('input', () => {
  convFilterQuery = convFilterInput.value;
  renderConvList();
});

convFilterInput?.addEventListener('keydown', (e) => {
  if (e.key === 'Escape') {
    convFilterQuery = '';
    if (convFilterInput) convFilterInput.value = '';
    renderConvList();
  }
});

document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape') {
    if (convFilterQuery && convFilterInput) {
      convFilterQuery = '';
      convFilterInput.value = '';
      renderConvList();
      return;
    }
  }
  if (e.key !== '/' || e.metaKey || e.ctrlKey || e.altKey) return;
  const tag = (document.activeElement?.tagName || '').toLowerCase();
  if (tag === 'input' || tag === 'textarea' || tag === 'select') return;
  if (!convFilterInput) return;
  e.preventDefault();
  convFilterInput.focus();
  convFilterInput.select();
});

mountGrokToolbar({ pageHome: 'build' });

startThemeWatcher();
const urlParams = new URLSearchParams(location.search);

initModels().then(() => refresh().then(() => {
  const convParam = urlParams.get('conv');
  if (convParam && conversations.some((c) => c.id === convParam)) {
    selectConv(convParam);
    input.focus();
  } else if (!chatConversations().length) {
    newChat();
  }
  startRemotePoll();
  consumePendingApp();
}));

// ---- Grok image search pickup: the native drag-select (menu or the sidebar
// button via /api/region-search) writes a one-shot pending image; poll for it
// instead of the old ?imagesearch=1 panel NAVIGATION, which reloaded this page
// and killed every in-flight stream (only the newest search survived).
let pendingImagePollBusy = false;
async function checkPendingImageSearch() {
  if (pendingImagePollBusy || document.visibilityState !== 'visible') return;
  pendingImagePollBusy = true;
  try {
    const pending = await api('/api/pending-image').catch(() => null);
    if (pending && pending.image) runImageSearch(pending);  // not awaited: searches run concurrently
  } finally {
    pendingImagePollBusy = false;
  }
}
setInterval(checkPendingImageSearch, 3000);
document.addEventListener('visibilitychange', () => {
  if (document.visibilityState === 'visible') checkPendingImageSearch();
});

// Cross-platform "update available" banner (no-op on macOS, where Sparkle's
// native dialog handles it). The gateway only checks upstream every ~6h, so a
// mount on load plus a recheck on visibilitychange is plenty.
mountUpdateBanner();

// The side panel keeps its WebContents alive across close/open, so a stale
// error / "thinking" bubble from a previous failed send lingers when reopened.
// On reopen, re-render the active conversation from its saved messages (errors
// aren't persisted, so they clear) — keeping the last conversation but clean.
document.addEventListener('visibilitychange', () => {
  if (document.visibilityState !== 'visible') {
    stopRemotePoll();
    return;
  }
  refresh().then(() => startRemotePoll()).catch(() => {});
  mountUpdateBanner();  // recheck for a newer release on reopen
  if (isRunning(activeId)) return;
  if (!activeId) return;
  const conv = conversations.find((c) => c.id === activeId);
  if (conv) renderMessages(conv);
});

// ---- App handoff: auto-select + auto-send a freshly created app conversation ----
// /apps (same gateway origin, separate persistent WebContents) writes
//   localStorage['xplorer_pending_app'] = { conv, prompt, ts }
// The side panel WebContents persists and loads '/' only once, so we pick it up
// via localStorage + 'storage'/visibilitychange, not a per-open URL param.
const PENDING_APP_KEY = 'xplorer_pending_app';
let consumingPendingApp = false;
async function consumePendingApp() {
  if (consumingPendingApp) return;
  let pend;
  try { pend = JSON.parse(localStorage.getItem(PENDING_APP_KEY) || 'null'); }
  catch { pend = null; }
  if (!pend || !pend.conv || !pend.prompt) return;
  consumingPendingApp = true;
  try {
    if (!conversations.some((c) => c.id === pend.conv)) {
      await refresh();
    }
    if (!conversations.some((c) => c.id === pend.conv)) return;
    localStorage.removeItem(PENDING_APP_KEY);  // claim BEFORE sending -> dedupe
    selectConv(pend.conv);
    input.focus();
    sendMessage(pend.prompt, { convId: pend.conv });  // kind=app -> build/stream
  } finally {
    consumingPendingApp = false;
  }
}
window.addEventListener('storage', (e) => {
  if (e.key && e.key !== PENDING_APP_KEY) return;
  if (e.newValue == null) return;
  consumePendingApp();
});
document.addEventListener('visibilitychange', () => {
  if (document.visibilityState === 'visible') consumePendingApp();
});
// Settings > AI Providers can hide, modify, or change default models; follow live.
window.addEventListener('storage', async (e) => {
  if (e.key === MODEL_STORAGE_KEY && e.newValue) {
    activeModel = usableModel(e.newValue);
    syncAllModelSelects();
    syncAssistantName();
    return;
  }
  if (e.key !== HIDDEN_PROVIDERS_KEY && e.key !== CLI_PROVIDERS_SYNC_KEY) return;
  models = visibleModels(await fetchModels());
  activeModel = usableModel(activeModel);
  syncAllModelSelects();
  syncAssistantName();
});
