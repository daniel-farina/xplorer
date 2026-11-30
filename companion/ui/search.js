const $ = (s) => document.querySelector(s);
const form = $('#search-form');
const input = $('#q');
const submitBtn = $('#search-submit') || form?.querySelector('button[type="submit"]');
const modesEl = $('#search-modes');
const leadIcon = $('#search-lead-icon');
const errorEl = $('#search-error');
const engineSelect = $('#search-engine-select');
const imageProviderSelect = $('#image-provider-select');
const enginePillWrap = $('#engine-pill-wrap');
const enginePillLabel = $('#engine-pill-label');

const SEARCH_ENGINE_SYNC_KEY = 'xplorer_search_engine_sync';
const IMAGE_PROVIDER_STORAGE_KEY = 'xplorer_image_provider';

const IMAGE_PROVIDERS = {
  openai: {
    name: 'ChatGPT (OpenAI)',
    buildUrl: async (q) => `https://chatgpt.com/?q=${encodeURIComponent(`Create an image: ${q}`)}`,
  },
  grok: {
    name: 'Grok Imagine',
    buildUrl: async (q) => await imagineUrlForQuery(q, 'https://grok.com/imagine'),
  },
  gemini: {
    name: 'Google Gemini',
    buildUrl: async (q) => `https://gemini.google.com/app?q=${encodeURIComponent(`Generate an image: ${q}`)}`,
    copyPrompt: true,
  },
  whisk: {
    name: 'Google Whisk',
    buildUrl: async () => 'https://labs.google/fx/tools/whisk',
    copyPrompt: true,
  },
  bing: {
    name: 'Bing Image Creator',
    buildUrl: async (q) => `https://www.bing.com/images/create?q=${encodeURIComponent(q)}`,
  },
  ideogram: {
    name: 'Ideogram',
    buildUrl: async () => 'https://ideogram.ai/',
    copyPrompt: true,
  },
  midjourney: {
    name: 'Midjourney',
    buildUrl: async () => 'https://www.midjourney.com/imagine',
    copyPrompt: true,
  },
  leonardo: {
    name: 'Leonardo AI',
    buildUrl: async () => 'https://app.leonardo.ai/image-generation',
    copyPrompt: true,
  },
};

function getStoredImageProvider() {
  try {
    const saved = localStorage.getItem(IMAGE_PROVIDER_STORAGE_KEY);
    if (saved && IMAGE_PROVIDERS[saved]) return saved;
  } catch { /* ignore */ }
  return 'openai';
}

let activeImageProvider = getStoredImageProvider();
if (imageProviderSelect) imageProviderSelect.value = activeImageProvider;

let mode = 'web';
let activeEngine = {
  id: 'google',
  name: 'Google',
  keyword: 'google.com',
  search_url: 'https://www.google.com/search?q={searchTerms}',
};

const LEAD_ICONS = {
  web: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="11" cy="11" r="7"/><path d="M21 21l-4.3-4.3"/></svg>',
  imagine: '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 3l1.9 5.1L19 10l-5.1 1.9L12 17l-1.9-5.1L5 10l5.1-1.9z"/></svg>',
};

function showSearchError(msg) {
  if (!errorEl) return;
  errorEl.textContent = msg || '';
  errorEl.hidden = !msg;
}

function updatePlaceholder() {
  if (!input) return;
  if (mode === 'imagine') {
    const pname = IMAGE_PROVIDERS[activeImageProvider]?.name || 'AI';
    input.placeholder = `Describe an image to create with ${pname}…`;
  } else {
    const name = activeEngine?.name || 'the web';
    input.placeholder = `Search ${name} or enter a URL…`;
  }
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
  const isImg = mode === 'imagine';
  modesEl?.querySelectorAll('[data-mode]').forEach((btn) => {
    btn.classList.toggle('active', btn.dataset.mode === mode);
  });
  if (leadIcon) leadIcon.innerHTML = LEAD_ICONS[mode] || LEAD_ICONS.web;
  const label = submitBtn?.querySelector('span');
  if (label) label.textContent = isImg ? 'Create' : 'Search';
  if (enginePillLabel) enginePillLabel.textContent = isImg ? 'Generator' : 'Engine';
  if (enginePillWrap) {
    enginePillWrap.title = isImg
      ? 'AI image generator provider'
      : 'Default search engine (syncs with address bar)';
  }
  if (engineSelect) engineSelect.hidden = isImg;
  if (imageProviderSelect) imageProviderSelect.hidden = !isImg;
  updatePlaceholder();
  showSearchError('');
  syncUrl();
  persistSearchMode(mode);
}

function looksLikeDirectUrl(raw) {
  const s = raw.trim();
  if (!s || /\s/.test(s)) return null;
  if (/^https?:\/\//i.test(s)) return s;
  if (/^localhost(:\d+)?(\/|$)/i.test(s) || /^127\.0\.0\.1(:\d+)?(\/|$)/.test(s)) {
    return `http://${s}`;
  }
  if (/^[a-z0-9-]+(\.[a-z0-9-]+)+([/:?#].*)?$/i.test(s)) {
    return `https://${s}`;
  }
  return null;
}

function applyEnginesSnapshot(data) {
  if (!data) return;
  if (data.default_engine && data.default_engine.name) {
    activeEngine = data.default_engine;
  }
  if (engineSelect) {
    const presets = Array.isArray(data.presets) ? data.presets : [];
    const custom = Array.isArray(data.custom_engines) ? data.custom_engines : [];
    if (presets.length || custom.length) {
      engineSelect.innerHTML = '';
      for (const p of presets) {
        const opt = document.createElement('option');
        opt.value = p.id;
        opt.textContent = p.name;
        engineSelect.appendChild(opt);
      }
      if (custom.length) {
        const grp = document.createElement('optgroup');
        grp.label = 'Custom';
        for (const c of custom) {
          const opt = document.createElement('option');
          opt.value = c.keyword || c.id;
          opt.textContent = c.name;
          grp.appendChild(opt);
        }
        engineSelect.appendChild(grp);
      }
    }
    const selVal = activeEngine?.id || activeEngine?.keyword || '';
    if (selVal && [...engineSelect.options].some((o) => o.value === selVal)) {
      engineSelect.value = selVal;
    }
    engineSelect.disabled = !!data.is_managed;
  }
  updatePlaceholder();
}

async function loadSearchEngines() {
  try {
    const res = await fetch('/api/search-engines', { cache: 'no-store' });
    if (!res.ok) return;
    applyEnginesSnapshot(await res.json());
  } catch {
    // Keep defaults if gateway is unavailable.
  }
}

engineSelect?.addEventListener('change', async () => {
  const chosen = engineSelect.value;
  if (!chosen) return;
  try {
    const res = await fetch('/api/search-engines/default', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ id: chosen }),
    });
    const data = await res.json();
    if (!res.ok || data.error) {
      showSearchError(data.error || 'Could not change search engine');
      await loadSearchEngines();
      return;
    }
    applyEnginesSnapshot(data);
    try { localStorage.setItem(SEARCH_ENGINE_SYNC_KEY, String(Date.now())); } catch {}
    showSearchError('');
    input?.focus();
  } catch (err) {
    showSearchError(`Could not change search engine: ${err.message}`);
  }
});

imageProviderSelect?.addEventListener('change', () => {
  const chosen = imageProviderSelect.value;
  if (!IMAGE_PROVIDERS[chosen]) return;
  activeImageProvider = chosen;
  try { localStorage.setItem(IMAGE_PROVIDER_STORAGE_KEY, chosen); } catch {}
  updatePlaceholder();
  input?.focus();
});

async function executeSearch(query) {
  showSearchError('');
  const direct = mode === 'web' ? looksLikeDirectUrl(query) : null;
  if (direct) {
    window.location.href = direct;
    return;
  }
  if (submitBtn) submitBtn.disabled = true;
  try {
    if (mode === 'imagine') {
      const provider = IMAGE_PROVIDERS[activeImageProvider] || IMAGE_PROVIDERS.openai;
      if (provider.copyPrompt && navigator.clipboard?.writeText) {
        try { await navigator.clipboard.writeText(query.trim()); } catch { /* ignore */ }
      }
      window.location.href = await provider.buildUrl(query.trim());
      return;
    }
    const engId = activeEngine?.id || '';
    if (engId === 'grok') {
      window.location.href = `https://grok.com/?q=${encodeURIComponent(query.trim())}`;
      return;
    }
    if (engId === 'xplor_ai') {
      window.location.href = `/?q=${encodeURIComponent(query.trim())}`;
      return;
    }
    const res = await fetch(`/api/search/resolve?q=${encodeURIComponent(query.trim())}`, {
      cache: 'no-store',
    });
    if (res.ok) {
      const data = await res.json();
      if (data.url) {
        window.location.href = data.url;
        return;
      }
    }
    const tpl = activeEngine?.search_url || 'https://www.google.com/search?q={searchTerms}';
    window.location.href = tpl.replace('{searchTerms}', encodeURIComponent(query.trim()));
  } catch (err) {
    showSearchError(`Search failed: ${err.message}`);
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
  await executeSearch(q);
});

input?.addEventListener('input', () => {
  showSearchError('');
  persistSearchQuery(input.value.trim());
  syncUrl();
});

window.addEventListener('storage', (e) => {
  if (e.key === SEARCH_ENGINE_SYNC_KEY) loadSearchEngines();
  if (e.key === IMAGE_PROVIDER_STORAGE_KEY && imageProviderSelect) {
    activeImageProvider = getStoredImageProvider();
    imageProviderSelect.value = activeImageProvider;
    updatePlaceholder();
  }
});
document.addEventListener('visibilitychange', () => {
  if (document.visibilityState === 'visible') loadSearchEngines();
});

startThemeWatcher();
loadSearchEngines();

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
  loadSearchEngines().then(() => executeSearch(urlQuery));
}
