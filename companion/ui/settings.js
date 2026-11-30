const statusEl = document.getElementById('settings-status');
const searchHome = document.getElementById('search-home');
const chatModel = document.getElementById('chat-model');
const searchModel = document.getElementById('search-model');
const browserTheme = document.getElementById('browser-theme');
const maxTurns = document.getElementById('max-turns');

let statusTimer = null;
function setStatus(msg, kind = '', autoClearMs = 0) {
  if (!statusEl) return;
  if (statusTimer) { clearTimeout(statusTimer); statusTimer = null; }
  statusEl.textContent = msg;
  statusEl.className = 'settings-status settings-toast' + (kind ? ` ${kind}` : '');
  if (autoClearMs > 0 && msg) {
    statusTimer = setTimeout(() => { statusEl.textContent = ''; statusTimer = null; }, autoClearMs);
  }
}

function fillSelect(select, models, selected) {
  populateModelSelect(select, models, selected);
}

// Provider cards: a status badge and the "show in chat" switch.
function setBadge(id, text, kind) {
  const el = document.getElementById(id);
  if (!el) return;
  el.textContent = text;
  el.className = `provider-badge ${kind}`;
}

(function setupProviderToggles() {
  const hidden = new Set(getHiddenProviders());
  document.querySelectorAll('[data-provider-toggle]').forEach((box) => {
    box.checked = !hidden.has(box.dataset.providerToggle);
    box.addEventListener('change', () => {
      setProviderHidden(box.dataset.providerToggle, !box.checked);
      setStatus(box.checked ? 'Shown in the chat model list' : 'Hidden from the chat model list', 'ok');
    });
  });
})();

document.getElementById('open-chrome-settings')?.addEventListener('click', () => {
  fetch('/api/open-chrome-settings', { method: 'POST' }).catch(() => {});
});

function syncThemePills(scheme) {
  document.querySelectorAll('.theme-pill[data-scheme]').forEach((btn) => {
    const active = btn.dataset.scheme === scheme;
    btn.classList.toggle('active', active);
    btn.setAttribute('aria-checked', active ? 'true' : 'false');
  });
}

document.querySelectorAll('.theme-pill[data-scheme]').forEach((btn) => {
  btn.addEventListener('click', () => {
    if (!browserTheme) return;
    browserTheme.value = btn.dataset.scheme;
    syncThemePills(btn.dataset.scheme);
    browserTheme.dispatchEvent(new Event('change'));
  });
});

async function loadTheme() {
  try {
    const res = await fetch('/api/theme');
    if (!res.ok) return;
    const data = await res.json();
    if (browserTheme && data.color_scheme) {
      browserTheme.value = data.color_scheme;
      syncThemePills(data.color_scheme);
    }
  } catch { /* ignore */ }
}

// --------------------------------------------------------------------------
// Search Engine settings (unified with Omnibox + New Tab /search).
// --------------------------------------------------------------------------
const defaultSearchEngineSelect = document.getElementById('default-search-engine');
const customEnginesList = document.getElementById('custom-engines-list');
const SEARCH_ENGINE_SYNC_KEY = 'xplorer_search_engine_sync';

function renderSearchEngines(data) {
  if (!data || !defaultSearchEngineSelect) return;
  const presets = Array.isArray(data.presets) ? data.presets : [];
  const custom = Array.isArray(data.custom_engines) ? data.custom_engines : [];
  defaultSearchEngineSelect.innerHTML = '';
  for (const p of presets) {
    const opt = document.createElement('option');
    opt.value = p.id;
    opt.textContent = p.name;
    defaultSearchEngineSelect.appendChild(opt);
  }
  if (custom.length) {
    const grp = document.createElement('optgroup');
    grp.label = 'Custom';
    for (const c of custom) {
      const opt = document.createElement('option');
      opt.value = c.keyword || c.id;
      opt.textContent = `${c.name} (${c.keyword})`;
      grp.appendChild(opt);
    }
    defaultSearchEngineSelect.appendChild(grp);
  }
  const activeId = data.default_engine?.id || data.default_engine?.keyword || '';
  if (activeId && [...defaultSearchEngineSelect.options].some((o) => o.value === activeId)) {
    defaultSearchEngineSelect.value = activeId;
  }
  defaultSearchEngineSelect.disabled = !!data.is_managed;

  if (customEnginesList) {
    customEnginesList.innerHTML = '';
    const userCustom = custom.filter((c) => !c.prepopulated);
    for (const c of userCustom) {
      const row = document.createElement('div');
      row.className = 'cli-row installed';
      row.innerHTML = `
        <div class="cli-row-main">
          <div class="cli-row-info">
            <strong>${escapeHtml(c.name)}</strong>
            <span class="cli-row-path">${escapeHtml(c.keyword)} · ${escapeHtml(c.search_url)}</span>
          </div>
          <div class="cli-row-actions">
            ${c.is_default ? '<span class="provider-badge on">Default</span>' : `<button type="button" class="settings-btn settings-btn-sm" data-se-delete="${escapeHtml(c.keyword)}">Remove</button>`}
          </div>
        </div>`;
      customEnginesList.appendChild(row);
    }
    customEnginesList.querySelectorAll('[data-se-delete]').forEach((btn) => {
      btn.addEventListener('click', async () => {
        const kw = btn.dataset.seDelete;
        try {
          const res = await fetch(`/api/search-engines/custom?keyword=${encodeURIComponent(kw)}`, { method: 'DELETE' });
          const next = await res.json();
          if (!res.ok || next.error) throw new Error(next.error || res.statusText);
          renderSearchEngines(next);
          try { localStorage.setItem(SEARCH_ENGINE_SYNC_KEY, String(Date.now())); } catch {}
          setStatus('Removed search engine', 'ok', 2000);
        } catch (e) {
          setStatus(e.message || 'Could not remove search engine', 'err');
        }
      });
    });
  }
}

async function loadSearchEngines() {
  if (!defaultSearchEngineSelect) return;
  try {
    const res = await fetch('/api/search-engines', { cache: 'no-store' });
    if (res.ok) renderSearchEngines(await res.json());
  } catch { /* ignore */ }
}

defaultSearchEngineSelect?.addEventListener('change', async () => {
  const chosen = defaultSearchEngineSelect.value;
  if (!chosen) return;
  setStatus('Updating search engine…');
  try {
    const res = await fetch('/api/search-engines/default', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ id: chosen }),
    });
    const data = await res.json();
    if (!res.ok || data.error) throw new Error(data.error || res.statusText);
    renderSearchEngines(data);
    try { localStorage.setItem(SEARCH_ENGINE_SYNC_KEY, String(Date.now())); } catch {}
    setStatus(`Search engine set to ${data.default_engine?.name || chosen}`, 'ok', 2200);
  } catch (e) {
    setStatus(e.message || 'Could not update search engine', 'err');
    loadSearchEngines();
  }
});

(function setupAddSearchEngineForm() {
  const toggleBtn = document.getElementById('se-add-toggle');
  const form = document.getElementById('se-add-form');
  const cancelBtn = document.getElementById('se-new-cancel');
  if (!toggleBtn || !form) return;
  toggleBtn.addEventListener('click', () => {
    form.hidden = !form.hidden;
    if (!form.hidden) document.getElementById('se-new-name')?.focus();
  });
  cancelBtn?.addEventListener('click', () => {
    form.hidden = true;
    form.reset();
  });
  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    const submitBtn = document.getElementById('se-new-submit');
    const name = document.getElementById('se-new-name').value.trim();
    const keyword = document.getElementById('se-new-keyword').value.trim();
    const url = document.getElementById('se-new-url').value.trim();
    const make_default = !!document.getElementById('se-new-default')?.checked;
    if (!name || !keyword || !url) return;
    if (submitBtn) submitBtn.disabled = true;
    try {
      const res = await fetch('/api/search-engines/custom', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name, keyword, url, make_default }),
      });
      const data = await res.json();
      if (!res.ok || data.error) throw new Error(data.error || res.statusText);
      form.reset();
      form.hidden = true;
      renderSearchEngines(data);
      try { localStorage.setItem(SEARCH_ENGINE_SYNC_KEY, String(Date.now())); } catch {}
      setStatus(`Added ${name}`, 'ok', 2200);
    } catch (e) {
      setStatus(e.message || 'Could not add search engine', 'err');
    } finally {
      if (submitBtn) submitBtn.disabled = false;
    }
  });
})();

async function init() {
  startThemeWatcher();
  const settings = await fetchSettings();
  const models = settings.models || await fetchModels();

  if (searchHome) searchHome.value = settings.search_home || SEARCH_HOME_WEB;
  fillSelect(chatModel, models, settings.model || DEFAULT_MODEL);
  fillSelect(searchModel, models, settings.search_model || SEARCH_DEFAULT_MODEL);
  if (maxTurns) maxTurns.value = settings.max_turns || 50;

  // Populate bookmarks & favorites from the single initial settings fetch (no extra round-trips).
  populateBookmarksFromSettings(settings);
  populateFavoritesFromSettings(settings);

  await Promise.all([
    loadSearchEngines(),
    loadSpaces(),
    loadArchive(),
    loadCliProviders(false),
    loadAccount(),
    loadClaude(),
    loadTheme(),
    loadUpdates(),
  ]);
}

// --------------------------------------------------------------------------
// Arc-style Spaces & Auto-Archive settings.
// --------------------------------------------------------------------------
const spacesListEl = document.getElementById('spaces-list');
const spacesCountEl = document.getElementById('spaces-count');

function renderSpaces(data) {
  if (!spacesListEl || !data) return;
  const spaces = Array.isArray(data.spaces) ? data.spaces : [];
  if (spacesCountEl) {
    spacesCountEl.textContent = `${spaces.length} ${spaces.length === 1 ? 'space' : 'spaces'}`;
    spacesCountEl.className = 'provider-badge on';
  }
  spacesListEl.innerHTML = '';
  for (const s of spaces) {
    const row = document.createElement('div');
    row.className = 'cli-row installed';
    const dotColor = /^#[0-9a-fA-F]{6}$/.test(s.color || '') ? s.color : '#7D8794';
    row.innerHTML = `
      <div class="cli-row-main">
        <div class="cli-row-info" style="flex-direction:row;align-items:center;gap:10px">
          <span style="width:14px;height:14px;border-radius:50%;background:${dotColor};border:1px solid rgba(128,128,128,.35);flex-shrink:0;display:inline-block"></span>
          <strong>${escapeHtml(s.name)}</strong>
        </div>
        <div class="cli-row-actions">
          ${s.active ? '<span class="provider-badge on">Active</span>' : `<button type="button" class="settings-btn settings-btn-sm" data-space-switch="${escapeHtml(s.id)}">Switch</button>`}
          ${spaces.length > 1 ? `<button type="button" class="settings-btn settings-btn-sm" data-space-delete="${escapeHtml(s.id)}">Delete</button>` : ''}
        </div>
      </div>`;
    spacesListEl.appendChild(row);
  }
  spacesListEl.querySelectorAll('[data-space-switch]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      try {
        const res = await fetch('/api/spaces/active', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id: btn.dataset.spaceSwitch }),
        });
        const next = await res.json();
        if (!res.ok || next.error) throw new Error(next.error || res.statusText);
        renderSpaces(next);
        setStatus('Switched Space', 'ok', 1800);
      } catch (e) {
        setStatus(e.message || 'Could not switch Space', 'err');
      }
    });
  });
  spacesListEl.querySelectorAll('[data-space-delete]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      try {
        const res = await fetch(`/api/spaces?id=${encodeURIComponent(btn.dataset.spaceDelete)}`, { method: 'DELETE' });
        const next = await res.json();
        if (!res.ok || next.error) throw new Error(next.error || res.statusText);
        renderSpaces(next);
        setStatus('Deleted Space', 'ok', 1800);
      } catch (e) {
        setStatus(e.message || 'Could not delete Space', 'err');
      }
    });
  });
}

async function loadSpaces() {
  if (!spacesListEl) return;
  try {
    const res = await fetch('/api/spaces', { cache: 'no-store' });
    if (res.ok) renderSpaces(await res.json());
  } catch { /* ignore */ }
}

(function setupSpaceForm() {
  const toggleBtn = document.getElementById('space-add-toggle');
  const form = document.getElementById('space-add-form');
  const cancelBtn = document.getElementById('space-new-cancel');
  if (!toggleBtn || !form) return;
  toggleBtn.addEventListener('click', () => {
    form.hidden = !form.hidden;
    if (!form.hidden) document.getElementById('space-new-name')?.focus();
  });
  cancelBtn?.addEventListener('click', () => { form.hidden = true; form.reset(); });
  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    const name = document.getElementById('space-new-name').value.trim();
    const color = document.getElementById('space-new-color').value || '#8CABE4';
    if (!name) return;
    try {
      const res = await fetch('/api/spaces', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name, color, activate: true }),
      });
      const data = await res.json();
      if (!res.ok || data.error) throw new Error(data.error || res.statusText);
      form.reset();
      form.hidden = true;
      renderSpaces(data);
      setStatus(`Created Space "${name}"`, 'ok', 2000);
    } catch (e) {
      setStatus(e.message || 'Could not create Space', 'err');
    }
  });
})();

const autoArchiveSelect = document.getElementById('auto-archive-hours');
const archiveListEl = document.getElementById('archive-list');
const archiveCountEl = document.getElementById('archive-count');
const archiveClearBtn = document.getElementById('archive-clear');

function renderArchive(data) {
  if (!data) return;
  if (autoArchiveSelect && typeof data.auto_archive_hours === 'number') {
    autoArchiveSelect.value = String(data.auto_archive_hours);
  }
  const items = Array.isArray(data.items) ? data.items : [];
  if (archiveCountEl) {
    archiveCountEl.textContent = items.length ? `${items.length} archived` : 'Empty';
    archiveCountEl.className = items.length ? 'provider-badge on' : 'provider-badge';
  }
  if (archiveClearBtn) archiveClearBtn.hidden = items.length === 0;
  if (!archiveListEl) return;
  archiveListEl.innerHTML = '';
  if (!items.length) {
    archiveListEl.innerHTML = '<p class="settings-hint">No archived tabs yet. Click <b>Clear</b> next to Today in the sidebar to archive loose tabs.</p>';
    return;
  }
  for (const item of items.slice(0, 50)) {
    const row = document.createElement('div');
    row.className = 'cli-row installed';
    row.innerHTML = `
      <div class="cli-row-main">
        <div class="cli-row-info">
          <strong>${escapeHtml(item.title || item.url)}</strong>
          <span class="cli-row-path">${escapeHtml(item.url)}</span>
        </div>
        <div class="cli-row-actions">
          <button type="button" class="settings-btn settings-btn-sm" data-archive-restore="${escapeHtml(item.id)}">Restore</button>
        </div>
      </div>`;
    archiveListEl.appendChild(row);
  }
  archiveListEl.querySelectorAll('[data-archive-restore]').forEach((btn) => {
    btn.addEventListener('click', async () => {
      try {
        const res = await fetch('/api/archive/restore', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id: btn.dataset.archiveRestore }),
        });
        const next = await res.json();
        if (!res.ok || next.error) throw new Error(next.error || res.statusText);
        renderArchive({ auto_archive_hours: Number(autoArchiveSelect?.value || 0), items: next.items || [] });
        setStatus('Restored tab', 'ok', 1800);
      } catch (e) {
        setStatus(e.message || 'Could not restore tab', 'err');
      }
    });
  });
}

async function loadArchive() {
  if (!autoArchiveSelect && !archiveListEl) return;
  try {
    const res = await fetch('/api/archive', { cache: 'no-store' });
    if (res.ok) renderArchive(await res.json());
  } catch { /* ignore */ }
}

autoArchiveSelect?.addEventListener('change', async () => {
  const hours = parseInt(autoArchiveSelect.value, 10) || 0;
  try {
    const res = await fetch('/api/archive/settings', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ auto_archive_hours: hours }),
    });
    const data = await res.json();
    if (!res.ok || data.error) throw new Error(data.error || res.statusText);
    setStatus(hours ? `Auto-archive set to ${autoArchiveSelect.options[autoArchiveSelect.selectedIndex].text}` : 'Auto-archive turned off', 'ok', 2200);
  } catch (e) {
    setStatus(e.message || 'Could not save auto-archive setting', 'err');
  }
});

archiveClearBtn?.addEventListener('click', async () => {
  try {
    const res = await fetch('/api/archive', { method: 'DELETE' });
    const data = await res.json();
    if (!res.ok || data.error) throw new Error(data.error || res.statusText);
    renderArchive({ auto_archive_hours: Number(autoArchiveSelect?.value || 0), items: data.items || [] });
    setStatus('Cleared archived tabs', 'ok', 1800);
  } catch (e) {
    setStatus(e.message || 'Could not clear archive', 'err');
  }
});

// --------------------------------------------------------------------------
// Pluggable Local AI CLI providers (Claude Code, Google Antigravity, Grok
// Build CLI, OpenAI Codex, Gemini CLI, Ollama, and custom user CLIs).
// --------------------------------------------------------------------------
async function refreshModelsDropdown() {
  try {
    const models = await fetchModels();
    fillSelect(chatModel, models, chatModel?.value || getStoredModel());
    fillSelect(searchModel, models, searchModel?.value || getStoredSearchModel());
  } catch { /* ignore */ }
  try {
    localStorage.setItem(CLI_PROVIDERS_SYNC_KEY, String(Date.now()));
  } catch { /* ignore */ }
}

function renderCliProviders(providers) {
  const listEl = document.getElementById('cli-providers-list');
  if (!listEl) return;
  const detected = (providers || []).filter((p) => p.installed).length;
  setBadge(
    'cli-providers-badge',
    detected ? `${detected} detected` : 'None detected',
    detected ? 'on' : 'off',
  );
  listEl.innerHTML = '';
  if (!providers || !providers.length) {
    const p = document.createElement('p');
    p.className = 'settings-hint';
    p.textContent = 'No CLI providers configured yet.';
    listEl.appendChild(p);
    return;
  }

  for (const p of providers) {
    const row = document.createElement('div');
    row.className = 'cli-row' + (p.installed ? ' installed' : ' missing') + (!p.enabled ? ' disabled' : '');

    const head = document.createElement('div');
    head.className = 'cli-row-head';

    const info = document.createElement('div');
    info.className = 'cli-meta';

    const titleLine = document.createElement('div');
    titleLine.className = 'cli-title-line';
    const nameEl = document.createElement('strong');
    nameEl.textContent = p.name;
    titleLine.appendChild(nameEl);

    const badge = document.createElement('span');
    badge.className = `provider-badge ${p.installed ? 'on' : 'off'}`;
    badge.textContent = p.installed ? 'Detected' : 'Not found';
    titleLine.appendChild(badge);

    if (!p.builtin) {
      const tag = document.createElement('span');
      tag.className = 'cli-custom-tag';
      tag.textContent = 'Custom';
      titleLine.appendChild(tag);
    }
    info.appendChild(titleLine);

    if (p.description) {
      const desc = document.createElement('div');
      desc.className = 'cli-desc';
      desc.textContent = p.description;
      info.appendChild(desc);
    }

    const pathLine = document.createElement('div');
    pathLine.className = 'cli-path';
    pathLine.textContent = p.installed
      ? p.resolved_path
      : `Binary "${p.override_path || p.binary}" not found on PATH`;
    info.appendChild(pathLine);

    const testRes = document.createElement('div');
    testRes.className = 'cli-test-result';
    testRes.hidden = true;
    info.appendChild(testRes);

    const actions = document.createElement('div');
    actions.className = 'cli-actions';

    const toggleWrap = document.createElement('label');
    toggleWrap.className = 'cli-enable-toggle';
    toggleWrap.title = p.enabled ? 'Enabled in chat model picker' : 'Disabled in chat model picker';
    const toggle = document.createElement('input');
    toggle.type = 'checkbox';
    toggle.checked = !!p.enabled;
    toggle.addEventListener('change', async () => {
      toggle.disabled = true;
      try {
        const res = await fetch('/api/cli-providers', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify({ id: p.id, enabled: toggle.checked }),
        });
        const data = await res.json();
        if (!res.ok || data.error) throw new Error(data.error || res.statusText);
        setStatus(`${p.name} ${toggle.checked ? 'enabled' : 'disabled'}`, 'ok');
        setTimeout(() => setStatus(''), 2000);
        renderCliProviders(data.providers);
        await refreshModelsDropdown();
      } catch (e) {
        toggle.checked = !toggle.checked;
        setStatus(e.message || 'Could not update provider', 'err');
      } finally {
        toggle.disabled = false;
      }
    });
    const toggleLabel = document.createElement('span');
    toggleLabel.textContent = p.enabled ? 'On' : 'Off';
    toggleWrap.append(toggle, toggleLabel);
    actions.appendChild(toggleWrap);

    const testBtn = document.createElement('button');
    testBtn.type = 'button';
    testBtn.className = 'settings-btn settings-btn-sm';
    testBtn.textContent = 'Test';
    testBtn.addEventListener('click', async () => {
      testBtn.disabled = true;
      testRes.hidden = false;
      testRes.className = 'cli-test-result';
      testRes.textContent = 'Testing…';
      try {
        const res = await fetch(`/api/cli-providers/${encodeURIComponent(p.id)}/test`, {
          method: 'POST',
          cache: 'no-store',
        });
        const data = await res.json();
        if (data.ok) {
          testRes.className = 'cli-test-result ok';
          testRes.textContent = `✓ ${data.version || 'Executable OK'}`;
        } else {
          testRes.className = 'cli-test-result err';
          testRes.textContent = data.error || 'Not found';
        }
      } catch (e) {
        testRes.className = 'cli-test-result err';
        testRes.textContent = e.message || 'Test failed';
      } finally {
        testBtn.disabled = false;
      }
    });
    actions.appendChild(testBtn);

    const cfgBtn = document.createElement('button');
    cfgBtn.type = 'button';
    cfgBtn.className = 'settings-btn settings-btn-sm';
    cfgBtn.textContent = 'Configure';
    actions.appendChild(cfgBtn);

    if (!p.builtin) {
      const delBtn = document.createElement('button');
      delBtn.type = 'button';
      delBtn.className = 'settings-btn settings-btn-sm cli-btn-danger';
      delBtn.textContent = 'Delete';
      delBtn.addEventListener('click', async () => {
        delBtn.disabled = true;
        try {
          const res = await fetch(`/api/cli-providers/${encodeURIComponent(p.id)}`, {
            method: 'DELETE',
          });
          const data = await res.json();
          if (!res.ok || data.error) throw new Error(data.error || res.statusText);
          setStatus(`Removed ${p.name}`, 'ok');
          setTimeout(() => setStatus(''), 2000);
          renderCliProviders(data.providers);
          await refreshModelsDropdown();
        } catch (e) {
          setStatus(e.message || 'Could not remove provider', 'err');
          delBtn.disabled = false;
        }
      });
      actions.appendChild(delBtn);
    }

    head.append(info, actions);
    row.appendChild(head);

    // Inline configuration drawer (binary path override, model flag, custom args).
    const drawer = document.createElement('div');
    drawer.className = 'cli-config-drawer';
    drawer.hidden = true;
    drawer.innerHTML =
      '<div class="cli-form-grid">' +
        '<label class="settings-field"><span>Binary path override</span><input type="text" data-k="override_path" placeholder="Auto-detect from PATH" autocomplete="off" spellcheck="false"></label>' +
        '<label class="settings-field"><span>Default model (optional)</span><input type="text" data-k="default_model" placeholder="CLI default" autocomplete="off" spellcheck="false"></label>' +
        '<label class="settings-field cli-form-span"><span>Custom args template (optional)</span><input type="text" data-k="args_template" placeholder="Leave blank for built-in flags, or use {{prompt}}" autocomplete="off" spellcheck="false"></label>' +
      '</div>' +
      '<div class="settings-actions"><button type="button" class="settings-btn settings-btn-sm settings-btn-primary" data-save>Save</button></div>';
    drawer.querySelector('[data-k="override_path"]').value = p.override_path || '';
    drawer.querySelector('[data-k="default_model"]').value = p.default_model || '';
    drawer.querySelector('[data-k="args_template"]').value = p.args_template || '';

    cfgBtn.addEventListener('click', () => {
      drawer.hidden = !drawer.hidden;
    });

    drawer.querySelector('[data-save]').addEventListener('click', async (ev) => {
      const btn = ev.currentTarget;
      btn.disabled = true;
      try {
        const payload = {
          id: p.id,
          override_path: drawer.querySelector('[data-k="override_path"]').value.trim(),
          default_model: drawer.querySelector('[data-k="default_model"]').value.trim(),
          args_template: drawer.querySelector('[data-k="args_template"]').value.trim(),
        };
        const res = await fetch('/api/cli-providers', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify(payload),
        });
        const data = await res.json();
        if (!res.ok || data.error) throw new Error(data.error || res.statusText);
        setStatus(`Saved ${p.name}`, 'ok');
        setTimeout(() => setStatus(''), 2000);
        renderCliProviders(data.providers);
        await refreshModelsDropdown();
      } catch (e) {
        setStatus(e.message || 'Could not save provider', 'err');
      } finally {
        btn.disabled = false;
      }
    });

    row.appendChild(drawer);
    listEl.appendChild(row);
  }
}

async function loadCliProviders(forceRefresh = false) {
  const listEl = document.getElementById('cli-providers-list');
  if (!listEl) return;
  try {
    const url = forceRefresh ? '/api/cli-providers?refresh=1' : '/api/cli-providers';
    const res = await fetch(url, { cache: 'no-store' });
    if (!res.ok) throw new Error('CLI providers endpoint unavailable');
    const data = await res.json();
    renderCliProviders(data.providers || []);
  } catch {
    setBadge('cli-providers-badge', 'Unavailable', 'off');
    listEl.innerHTML = '<p class="settings-hint">Could not load local CLI providers.</p>';
  }
}

document.getElementById('cli-rescan')?.addEventListener('click', async () => {
  setStatus('Scanning local CLIs & models…');
  await loadCliProviders(true);
  await refreshModelsDropdown();
  setStatus('Scan complete', 'ok', 1800);
});

(function setupAddCliForm() {
  const toggleBtn = document.getElementById('cli-add-toggle');
  const form = document.getElementById('cli-add-form');
  const cancelBtn = document.getElementById('cli-new-cancel');
  if (!toggleBtn || !form) return;

  toggleBtn.addEventListener('click', () => {
    form.hidden = !form.hidden;
    if (!form.hidden) document.getElementById('cli-new-name')?.focus();
  });
  cancelBtn?.addEventListener('click', () => {
    form.hidden = true;
    form.reset();
  });
  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    const submitBtn = document.getElementById('cli-new-submit');
    const name = document.getElementById('cli-new-name').value.trim();
    const binary = document.getElementById('cli-new-binary').value.trim();
    const args_template = document.getElementById('cli-new-args').value.trim();
    const format = document.getElementById('cli-new-format').value;
    const default_model = document.getElementById('cli-new-model').value.trim();
    if (!name || !binary) return;
    if (submitBtn) submitBtn.disabled = true;
    try {
      const res = await fetch('/api/cli-providers', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ name, binary, args_template, format, default_model, enabled: true }),
      });
      const data = await res.json();
      if (!res.ok || data.error) throw new Error(data.error || res.statusText);
      form.reset();
      form.hidden = true;
      renderCliProviders(data.providers);
      await refreshModelsDropdown();
      setStatus(`Added ${name}`, 'ok');
      setTimeout(() => setStatus(''), 2200);
    } catch (e) {
      setStatus(e.message || 'Could not add CLI provider', 'err');
    } finally {
      if (submitBtn) submitBtn.disabled = false;
    }
  });
})();

// Claude sign-in: Anthropic's ant CLI prints a Console authorize URL (opened
// in an Xplor tab by the gateway); the user pastes back the code it shows.
async function claudeStatus() {
  try {
    const res = await fetch('/api/claude/status', { cache: 'no-store' });
    if (res.ok) return await res.json();
  } catch { /* offline */ }
  return {};
}

async function loadClaude(prefetched) {
  const st = prefetched || await claudeStatus();
  const $c = (id) => document.getElementById(id);
  const status = $c('claude-status');
  if (!status) return;
  const install = $c('claude-install');
  const codeRow = $c('claude-code-row');
  const signin = $c('claude-signin');
  const signout = $c('claude-signout');
  const recheck = $c('claude-recheck');
  if (st.install_command) $c('claude-install-cmd').textContent = st.install_command;
  if (st.install_help) $c('claude-install-help').href = st.install_help;

  install.hidden = st.installed !== false;
  recheck.hidden = st.installed !== false;
  codeRow.hidden = !(st.running && st.url);
  signin.hidden = !st.installed || st.signed_in || (st.running && st.url);
  signout.hidden = !st.signed_in;
  setBadge('claude-badge',
    st.signed_in ? 'Connected' : (st.installed === false ? 'Needs setup' : 'Not connected'),
    st.signed_in ? 'on' : 'off');
  if (st.installed === false) status.textContent = 'The ant tool is not installed.';
  else if (st.signed_in) status.textContent = 'Signed in. Claude models are in the chat model list.';
  else if (st.running && st.url) status.textContent = 'Waiting for the code from the Claude tab.';
  else status.textContent = st.error ? `Sign-in failed: ${st.error}` : 'Not signed in';

  $c('claude-copy').onclick = async () => {
    const codeEl = $c('claude-install-cmd');
    try {
      await navigator.clipboard.writeText(codeEl.textContent);
      $c('claude-copy').textContent = 'Copied';
      setTimeout(() => { $c('claude-copy').textContent = 'Copy'; }, 1500);
    } catch {
      try {
        const sel = window.getSelection();
        const range = document.createRange();
        range.selectNodeContents(codeEl);
        sel.removeAllRanges();
        sel.addRange(range);
        document.execCommand('copy');
        $c('claude-copy').textContent = 'Copied';
        setTimeout(() => { $c('claude-copy').textContent = 'Copy'; }, 1500);
      } catch { /* user can copy selected text */ }
    }
  };
  recheck.onclick = () => loadClaude();
  signin.onclick = async () => {
    signin.disabled = true;
    status.textContent = 'Opening the Claude sign-in tab…';
    try {
      const res = await fetch('/api/claude/login', { method: 'POST', cache: 'no-store' });
      const next = await res.json();
      if (next.error && !next.running) throw new Error(next.error);
      await loadClaude(next.installed === undefined ? undefined : next);
      $c('claude-code')?.focus();
    } catch (e) {
      status.textContent = e.message || 'Could not start sign-in.';
    } finally {
      signin.disabled = false;
    }
  };
  const submit = $c('claude-code-submit');
  submit.onclick = async () => {
    const code = $c('claude-code').value.trim();
    if (!code) return;
    submit.disabled = true;
    status.textContent = 'Finishing sign-in…';
    try {
      const res = await fetch('/api/claude/code', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ code }),
      });
      const next = await res.json();
      $c('claude-code').value = '';
      if (next.installed === undefined) {
        await loadClaude();
      } else {
        await loadClaude(next);
      }
      if (next.signed_in) await refreshModelsDropdown();
      if (next.error && !next.signed_in) status.textContent = `Sign-in failed: ${next.error}`;
    } finally {
      submit.disabled = false;
    }
  };
  $c('claude-code').onkeydown = (e) => { if (e.key === 'Enter') submit.click(); };
  signout.onclick = async () => {
    signout.disabled = true;
    try {
      const res = await fetch('/api/claude/logout', { method: 'POST', cache: 'no-store' });
      const next = await res.json();
      await loadClaude(next.installed === undefined ? undefined : next);
      await refreshModelsDropdown();
    } finally {
      signout.disabled = false;
    }
  };
}

async function loadAccount() {
  const status = document.getElementById('account-status');
  const btn = document.getElementById('account-signin');
  const out = document.getElementById('account-signout');
  if (!status) return;
  let st = {};
  try {
    const res = await fetch('/api/grok/login', { cache: 'no-store' });
    if (res.ok) st = await res.json();
  } catch { /* unsigned */ }
  const signed = st.logged_in === true || st.has_token === true;
  setBadge('grok-badge', signed ? 'Connected' : 'Not connected', signed ? 'on' : 'off');
  status.textContent = signed
    ? (st.account ? `Signed in as ${st.account}` : 'Signed in to Grok')
    : 'Not signed in';
  if (out) {
    out.hidden = !signed;
    out.onclick = async () => {
      out.disabled = true;
      status.textContent = 'Signing out…';
      try {
        const res = await fetch('/api/grok/logout', { method: 'POST', cache: 'no-store' });
        if (!res.ok) throw new Error('Could not sign out.');
      } catch (e) {
        status.textContent = e.message || 'Could not sign out.';
        out.disabled = false;
        return;
      }
      out.disabled = false;
      await loadAccount();
      await refreshModelsDropdown();
    };
  }
  if (btn) {
    btn.hidden = signed;
    btn.onclick = async () => {
      btn.disabled = true;
      status.textContent = 'Opening sign-in…';
      try {
        const start = await fetch('/api/grok/login', { method: 'POST', cache: 'no-store' });
        if (!start.ok) throw new Error('Sign-in is unavailable.');
        let cur = await start.json();
        const deadline = Date.now() + 10 * 60 * 1000;
        while (Date.now() < deadline) {
          if (cur.ok || cur.logged_in) break;
          if (cur.done && !cur.ok) throw new Error(cur.error || 'Sign-in did not finish.');
          if (cur.message) status.textContent = cur.message;
          await new Promise((r) => setTimeout(r, 1200));
          const poll = await fetch('/api/grok/login', { cache: 'no-store' });
          cur = await poll.json();
        }
      } catch (e) {
        status.textContent = e.message || 'Could not sign in.';
        btn.disabled = false;
        return;
      }
      btn.disabled = false;
      await loadAccount();
      await refreshModelsDropdown();
    };
  }
}

async function persist(partial) {
  setStatus('Saving…');
  try {
    await saveSettings(partial);
    setStatus('Saved', 'ok', 2000);
  } catch (e) {
    setStatus(e.message, 'err');
  }
}

searchHome?.addEventListener('change', () => {
  persistSearchHome(searchHome.value);
  persist({ search_home: searchHome.value });
});

chatModel?.addEventListener('change', () => {
  persistModel(chatModel.value);
  persist({ model: chatModel.value });
});

searchModel?.addEventListener('change', () => {
  persistSearchModel(searchModel.value);
  persist({ search_model: searchModel.value });
});

maxTurns?.addEventListener('change', () => {
  let n = parseInt(maxTurns.value, 10);
  if (!Number.isFinite(n)) n = 50;
  n = Math.min(200, Math.max(1, n));
  maxTurns.value = String(n);
  persist({ max_turns: n });
});

browserTheme?.addEventListener('change', async () => {
  setStatus('Saving theme…');
  try {
    const res = await fetch('/api/theme', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ color_scheme: browserTheme.value }),
    });
    const data = await res.json();
    if (!res.ok) throw new Error(data.error || res.statusText);
    applySystemTheme(browserTheme.value);
    lastPaletteKey = null;
    applyBrowserPalette();
    try { localStorage.setItem('xplorer_theme_sync', String(Date.now())); } catch {}
    setStatus('Theme updated', 'ok', 2000);
  } catch (e) {
    setStatus(e.message, 'err');
  }
});

document.getElementById('replay-welcome')?.addEventListener('click', () => {
  window.location.href = '/welcome';
});

// --------------------------------------------------------------------------
// Sidebar pane switching (General / Bookmarks). Simple class/hidden toggle.
// --------------------------------------------------------------------------
const navButtons = document.querySelectorAll('.settings-nav-btn');
const panes = document.querySelectorAll('.settings-pane');
function showPane(name) {
  navButtons.forEach((b) => b.classList.toggle('active', b.dataset.pane === name));
  panes.forEach((p) => {
    const on = p.dataset.pane === name;
    p.classList.toggle('active', on);
    p.hidden = !on;
  });
}
navButtons.forEach((b) => {
  b.addEventListener('click', () => showPane(b.dataset.pane));
});
// Deep-link to a pane via URL fragment, e.g. /settings#bookmarks (the native
// "Manage bookmarks" group-header button opens this). Only honor a hash that
// names a real pane; otherwise leave the default (first) pane active.
function showPaneFromHash() {
  const name = (location.hash || '').replace(/^#/, '');
  if (name && [...panes].some((p) => p.dataset.pane === name)) {
    showPane(name);
  }
}
showPaneFromHash();
window.addEventListener('hashchange', showPaneFromHash);

// --------------------------------------------------------------------------
// Bookmarks editor. Config contract (stored top-level under "bookmarks") is an
// ORDERED ARRAY: [ {id, label, url} ]. Order in the array == tab order in the
// native "Bookmarks" group. The string "id" is parsed to an int64 by the C++
// seeder and stamped on the tab as TabOwnership::bookmark_node_id, so it must
// be a stable, unique, positive integer. Existing ids are preserved; a newly
// added row gets max(existing numeric ids)+1. Empty/invalid-url rows are
// dropped server-side. Empty list → built-in defaults re-seeded next launch.
// --------------------------------------------------------------------------
const bookmarksEditor = document.getElementById('bookmarks-editor');
const bookmarksStatus = document.getElementById('bookmarks-status');
const bookmarksAdd = document.getElementById('bookmarks-add');

function setBookmarksStatus(msg, kind = '') {
  if (!bookmarksStatus) return;
  bookmarksStatus.textContent = msg;
  bookmarksStatus.className = 'settings-status' + (kind ? ` ${kind}` : '');
}

/** Render one bookmark row: ▲▼ reorder + label + url + remove. */
function makeBookmarkRow(bm = {}) {
  const card = document.createElement('div');
  card.className = 'tb-pill';
  // Stash the id on the row so collect can preserve it (blank for new rows).
  card.dataset.bmId = bm.id != null ? String(bm.id) : '';

  const head = document.createElement('div');
  head.className = 'tb-pill-head';

  const order = document.createElement('div');
  order.className = 'tb-order';
  const up = document.createElement('button');
  up.type = 'button';
  up.className = 'tb-order-btn tb-up';
  up.title = 'Move up';
  up.textContent = '▲';
  up.addEventListener('click', () => {
    const prev = card.previousElementSibling;
    if (prev) card.parentNode.insertBefore(card, prev);
  });
  const down = document.createElement('button');
  down.type = 'button';
  down.className = 'tb-order-btn tb-down';
  down.title = 'Move down';
  down.textContent = '▼';
  down.addEventListener('click', () => {
    const next = card.nextElementSibling;
    if (next) card.parentNode.insertBefore(next, card);
  });
  order.append(up, down);

  const fields = document.createElement('div');
  fields.className = 'tb-fields';
  const label = document.createElement('input');
  label.type = 'text';
  label.className = 'tb-label';
  label.placeholder = 'Label';
  label.maxLength = 40;
  label.value = bm.label || '';
  const url = document.createElement('input');
  url.type = 'text';
  url.className = 'tb-href';
  url.placeholder = 'https://…';
  url.value = bm.url || '';
  fields.append(label, url);

  const remove = document.createElement('button');
  remove.type = 'button';
  remove.className = 'tb-pill-remove';
  remove.title = 'Remove bookmark';
  remove.textContent = '×';
  remove.addEventListener('click', () => card.remove());

  head.append(order, fields, remove);
  card.appendChild(head);
  return card;
}

/** Render the editor from a list of {id,label,url} objects. */
function renderBookmarksEditor(bookmarks) {
  if (!bookmarksEditor) return;
  bookmarksEditor.innerHTML = '';
  for (const bm of bookmarks) bookmarksEditor.appendChild(makeBookmarkRow(bm));
}

/** Largest numeric id currently in the editor (0 if none) — for new-row ids. */
function maxBookmarkId() {
  let max = 0;
  bookmarksEditor?.querySelectorAll('.tb-pill').forEach((card) => {
    const n = parseInt(card.dataset.bmId, 10);
    if (Number.isFinite(n) && n > max) max = n;
  });
  return max;
}

/** Collect [{id,label,url}], preserving ids and assigning ids to new rows. */
function collectBookmarks() {
  const out = [];
  if (!bookmarksEditor) return out;
  let nextId = maxBookmarkId() + 1;
  bookmarksEditor.querySelectorAll('.tb-pill').forEach((card) => {
    const label = card.querySelector('.tb-label')?.value.trim() || '';
    let url = card.querySelector('.tb-href')?.value.trim() || '';
    if (!url) return;
    if (!/^https?:\/\//i.test(url)) url = 'https://' + url;
    let id = card.dataset.bmId;
    if (!id) {
      id = String(nextId);
      nextId += 1;
      card.dataset.bmId = id;
    }
    out.push({ id, label, url });
  });
  return out;
}

function populateBookmarksFromSettings(settings) {
  let bookmarks = [];
  const stored = settings?.bookmarks;
  if (Array.isArray(stored)) {
    bookmarks = stored.map((b) => ({
      id: b.id != null ? String(b.id) : '',
      label: b.label || '',
      url: b.url || '',
    }));
  }
  renderBookmarksEditor(bookmarks);
}

async function loadBookmarksEditor() {
  try {
    populateBookmarksFromSettings(await fetchSettings());
  } catch (e) {
    setBookmarksStatus(e.message, 'err');
  }
}

bookmarksAdd?.addEventListener('click', () => {
  const card = makeBookmarkRow({ id: String(maxBookmarkId() + 1) });
  bookmarksEditor.appendChild(card);
  card.querySelector('.tb-label')?.focus();
});

document.getElementById('bookmarks-save')?.addEventListener('click', async () => {
  setBookmarksStatus('Saving…');
  try {
    await saveSettings({ bookmarks: collectBookmarks() });
    setBookmarksStatus('Saved — changes apply immediately in Xplor', 'ok');
    setTimeout(() => setBookmarksStatus(''), 3000);
    loadBookmarksEditor();
  } catch (e) {
    setBookmarksStatus(e.message, 'err');
  }
});

// --------------------------------------------------------------------------
// Favorites editor: the pinned app row, stored under "pinned_apps" as an
// ordered [{id,label,url}] (max 12). Same row UI as bookmarks.
// --------------------------------------------------------------------------
const favoritesEditor = document.getElementById('favorites-editor');
const favoritesStatus = document.getElementById('favorites-status');
const FAVORITES_MAX = 12;
let favoritesDirty = false;

function setFavoritesStatus(msg, kind = '') {
  if (!favoritesStatus) return;
  favoritesStatus.textContent = msg;
  favoritesStatus.className = 'settings-status' + (kind ? ` ${kind}` : '');
}

function syncFavoritesAdd() {
  const count = favoritesEditor ? favoritesEditor.children.length : 0;
  const add = document.getElementById('favorites-add');
  if (add) add.disabled = count >= FAVORITES_MAX;
  const badge = document.getElementById('favorites-count');
  if (badge) badge.textContent = `${count} / ${FAVORITES_MAX}`;
}

function populateFavoritesFromSettings(settings) {
  if (!favoritesEditor) return;
  let favorites = [];
  if (Array.isArray(settings?.pinned_apps)) {
    favorites = settings.pinned_apps.map((f, i) => ({
      id: f.id != null ? String(f.id) : String(i + 1),
      label: f.label || '',
      url: f.url || '',
    }));
  }
  favoritesEditor.innerHTML = '';
  for (const f of favorites) favoritesEditor.appendChild(makeBookmarkRow(f));
  favoritesDirty = false;
  syncFavoritesAdd();
}

async function loadFavoritesEditor() {
  if (!favoritesEditor) return;
  try {
    populateFavoritesFromSettings(await fetchSettings());
  } catch (e) {
    setFavoritesStatus(e.message, 'err');
  }
}

document.getElementById('favorites-add')?.addEventListener('click', () => {
  if (favoritesEditor.children.length >= FAVORITES_MAX) return;
  const card = makeBookmarkRow({ id: String(favoritesEditor.children.length + 1) });
  favoritesEditor.appendChild(card);
  card.querySelector('.tb-label')?.focus();
  favoritesDirty = true;
  syncFavoritesAdd();
});
favoritesEditor?.addEventListener('input', () => { favoritesDirty = true; });
favoritesEditor?.addEventListener('click', (e) => {
  if (e.target.closest('.tb-pill-remove') || e.target.closest('.tb-order-btn')) {
    favoritesDirty = true;
    setTimeout(syncFavoritesAdd, 0);
  }
});

document.getElementById('favorites-save')?.addEventListener('click', async () => {
  const list = [];
  favoritesEditor.querySelectorAll('.tb-pill').forEach((card, i) => {
    let url = card.querySelector('.tb-href')?.value.trim() || '';
    if (!url) return;
    if (!/^https?:\/\//i.test(url)) url = 'https://' + url;
    const label = (card.querySelector('.tb-label')?.value.trim() || '').slice(0, 40);
    list.push({ id: String(i + 1), label, url });
  });
  setFavoritesStatus('Saving…');
  try {
    await saveSettings({ pinned_apps: list });
    favoritesDirty = false;
    setFavoritesStatus('Saved. The sidebar updates right away.', 'ok');
    setTimeout(() => setFavoritesStatus(''), 3000);
    loadFavoritesEditor();
  } catch (e) {
    setFavoritesStatus(e.message, 'err');
  }
});

// Right-click edits in the sidebar change the same list — refresh on focus
// ONLY when the user has no unsaved edits in progress.
window.addEventListener('focus', () => {
  if (!favoritesDirty && !document.activeElement?.closest?.('#favorites-editor')) {
    loadFavoritesEditor();
  }
});

// --------------------------------------------------------------------------
// Updates pane. Driven by the macOS Sparkle bridge endpoints
// (/api/update/sparkle*). Those exist on macOS only; on other platforms the
// GET 404s (or reports unavailable) and we present a graceful read-only note.
// --------------------------------------------------------------------------
const updatesAutoCheck = document.getElementById('updates-auto-check');
const updatesCheckBtn = document.getElementById('updates-check-btn');
const updatesVersion = document.getElementById('updates-version');
const updatesStatusEl = document.getElementById('updates-status');

function setUpdatesStatus(msg, kind = '') {
  if (!updatesStatusEl) return;
  updatesStatusEl.textContent = msg;
  updatesStatusEl.className = 'settings-status' + (kind ? ` ${kind}` : '');
}

async function loadUpdates() {
  try {
    const res = await fetch('/api/update/controls');
    if (!res.ok) throw new Error('unavailable');
    const d = await res.json();
    if (!d.supported) throw new Error('unavailable');
    if (updatesAutoCheck) updatesAutoCheck.checked = !!d.auto_check;
    if (updatesVersion) updatesVersion.textContent = d.current_version || '—';
  } catch {
    // Not macOS, or the updater hasn't started — degrade gracefully.
    if (updatesAutoCheck) updatesAutoCheck.disabled = true;
    if (updatesCheckBtn) updatesCheckBtn.disabled = true;
    setUpdatesStatus('Updates are managed by your platform’s installer on this system.');
  }
}

updatesAutoCheck?.addEventListener('change', async () => {
  const prev = !updatesAutoCheck.checked;
  setUpdatesStatus('Saving…');
  try {
    const res = await fetch('/api/update/controls/auto-check', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ enabled: updatesAutoCheck.checked }),
    });
    const d = await res.json();
    if (!res.ok) throw new Error(d.error || res.statusText);
    updatesAutoCheck.checked = !!d.auto_check;
    setUpdatesStatus(
      updatesAutoCheck.checked
        ? 'Automatic update checks are on.'
        : 'Automatic update checks are off.',
      'ok',
    );
    setTimeout(() => setUpdatesStatus(''), 2500);
  } catch (e) {
    updatesAutoCheck.checked = prev;
    setUpdatesStatus(e.message, 'err');
  }
});

updatesCheckBtn?.addEventListener('click', async () => {
  setUpdatesStatus('Checking for updates…');
  try {
    const res = await fetch('/api/update/controls/check', { method: 'POST' });
    if (!res.ok) throw new Error(res.statusText);
    const st = await fetchUpdateStatus();
    if (st && st.os !== 'mac') {
      await new Promise((r) => setTimeout(r, 1800));
      const next = await fetchUpdateStatus();
      if (next && next.available) {
        setUpdatesStatus(`Xplor v${next.latest} is available.`, 'ok');
        mountUpdateBanner();
      } else if (next && next.error) {
        setUpdatesStatus(next.error, 'err');
      } else {
        setUpdatesStatus(`You're up to date (${next?.current || updatesVersion?.textContent || 'latest'}).`, 'ok');
      }
    } else {
      setUpdatesStatus('Checking — Xplor will show a dialog if an update is available.', 'ok');
      setTimeout(() => setUpdatesStatus(''), 4000);
    }
  } catch (e) {
    setUpdatesStatus(e.message, 'err');
  }
});

init().catch((e) => setStatus(e.message, 'err'));