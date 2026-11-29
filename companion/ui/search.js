const $ = (s) => document.querySelector(s);
const form = $('#search-form');
const input = $('#q');
const submitBtn = $('#search-submit') || form?.querySelector('button[type="submit"]');
const modesEl = $('#search-modes');
const leadIcon = $('#search-lead-icon');
const errorEl = $('#search-error');

let mode = 'web';

const LEAD_ICONS = {
  web: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="11" cy="11" r="7"/><path d="M21 21l-4.3-4.3"/></svg>',
  imagine: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 3l1.9 5.1L19 10l-5.1 1.9L12 17l-1.9-5.1L5 10l5.1-1.9z"/></svg>',
};

function showSearchError(msg) {
  if (!errorEl) return;
  errorEl.textContent = msg || '';
  errorEl.hidden = !msg;
}

function syncUrl() {
  const q = input.value.trim();
  const params = new URLSearchParams();
  if (mode !== 'web') params.set('mode', mode);
  if (q) params.set('q', q);
  const qs = params.toString();
  const next = `${location.pathname}${qs ? `?${qs}` : ''}`;
  if (location.pathname + location.search !== next) {
    history.replaceState(null, '', next);
  }
}

function setMode(next) {
  if (!['web', 'imagine'].includes(next)) next = 'web';
  mode = next;
  modesEl?.querySelectorAll('[data-mode]').forEach((btn) => {
    btn.classList.toggle('active', btn.dataset.mode === mode);
  });
  if (leadIcon) leadIcon.innerHTML = LEAD_ICONS[mode] || LEAD_ICONS.web;
  const label = submitBtn?.querySelector('span');
  if (label) label.textContent = mode === 'imagine' ? 'Create' : 'Search';
  input.placeholder = mode === 'imagine'
    ? 'Describe an image to imagine…'
    : 'Search the web with Grok…';
  showSearchError('');
  syncUrl();
  persistSearchMode(mode);
}

async function openGrokWebQuery(query) {
  showSearchError('');
  if (submitBtn) submitBtn.disabled = true;
  try {
    let dest;
    if (mode === 'imagine') {
      dest = await imagineUrlForQuery(query, 'https://grok.com/imagine');
    } else {
      const res = await fetch('/api/page/grok-web', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ query: query.trim() }),
      });
      const data = await res.json();
      if (!res.ok) throw new Error(data.error || res.statusText);
      if (!data.grok_url) throw new Error('missing grok_url');
      dest = data.grok_url;
    }
    window.location.href = dest;
  } catch (err) {
    showSearchError(`Could not open Grok: ${err.message}`);
  } finally {
    if (submitBtn) submitBtn.disabled = false;
  }
}

modesEl?.querySelectorAll('[data-mode]').forEach((btn) => {
  btn.addEventListener('click', () => {
    setMode(btn.dataset.mode);
    input?.focus();
  });
});

form?.addEventListener('submit', async (e) => {
  e.preventDefault();
  const q = input.value.trim();
  if (!q) return;
  persistSearchQuery(q);
  syncUrl();
  await openGrokWebQuery(q);
});

input?.addEventListener('input', () => {
  showSearchError('');
  persistSearchQuery(input.value.trim());
  syncUrl();
});

mountGrokToolbar({
  pageHome: SEARCH_HOME_WEB,
  onSwitch: async (saved, updated) => {
    const params = new URLSearchParams();
    const q = input.value.trim();
    if (q) params.set('q', q);
    if (mode !== 'web') params.set('mode', mode);
    const suffix = params.toString() ? `?${params.toString()}` : '';
    if (saved === SEARCH_HOME_BUILD) {
      window.location.href = `/${suffix}`;
    } else if (saved === SEARCH_HOME_WIKI) {
      window.location.href = wikiUrlForQuery(
        q || getStoredSearchQuery(),
        updated?.grok_wiki_url || 'https://grokipedia.com/',
      );
    } else {
      window.location.href = `/search${suffix}`;
    }
  },
});

startThemeWatcher();

async function initSearchModelFromSettings() {
  try {
    const settings = await fetchSettings();
    if (settings && settings.search_model) {
      persistSearchModel(settings.search_model);
    }
  } catch {
    // fall back to localStorage / default
  }
}

initSearchModelFromSettings().catch(() => {});

const urlParams = new URLSearchParams(location.search);
const modeParam = urlParams.get('mode');
if (modeParam && ['web', 'imagine'].includes(modeParam)) {
  setMode(modeParam);
} else {
  setMode(getStoredSearchMode() === 'imagine' ? 'imagine' : 'web');
}

const urlQuery = urlParams.get('q');
if (urlQuery) {
  input.value = urlQuery;
  syncUrl();
  openGrokWebQuery(urlQuery);
}
