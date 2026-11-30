// Logs page — polls GET /api/logs and renders a filterable, searchable table.
(function () {
  if (typeof startThemeWatcher === 'function') startThemeWatcher();
  const body = document.getElementById('logs-body');
  const empty = document.getElementById('logs-empty');
  const sourceSel = document.getElementById('log-source');
  const searchInput = document.getElementById('log-search');
  const levelBar = document.getElementById('log-levels');
  const autoChk = document.getElementById('log-auto');
  const refreshBtn = document.getElementById('log-refresh');

  const expanded = new Set();
  let timer = null;
  let lastEvents = [];
  let activeLevel = '';

  function esc(s) {
    return String(s == null ? '' : s).replace(/[&<>"']/g, (c) => ({
      '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;',
    }[c]));
  }

  const WIN_EPOCH_UNIX_MS = 11644473600000;
  function fmtTime(tsUs) {
    if (!tsUs) return '';
    const unixMs = tsUs / 1000 - WIN_EPOCH_UNIX_MS;
    const d = new Date(unixMs);
    if (isNaN(d.getTime())) return '';
    return d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' });
  }

  let lastRenderSig = '';
  let activeAbort = null;
  let searchDebounce = null;

  function keyOf(e) {
    return `${e.ts_us || ''}:${e.source || ''}:${e.event || ''}:${e.app_id || ''}:${(e.message || '').slice(0, 40)}`;
  }

  function render(events, force = false) {
    const q = (searchInput?.value || '').trim().toLowerCase();
    const filtered = events.filter((e) => {
      const level = (e.level || 'info').toLowerCase();
      if (activeLevel && level !== activeLevel) return false;
      if (!q) return true;
      const hay = `${e.source || ''} ${e.event || ''} ${e.message || ''} ${e.app_id || ''} ${e.detail || ''}`.toLowerCase();
      return hay.includes(q);
    });
    const sig = `${activeLevel}|${q}|${filtered.length}|${filtered[0]?.ts_us || ''}|${filtered[filtered.length - 1]?.ts_us || ''}|${[...expanded].join(',')}`;
    if (!force && sig === lastRenderSig) return;
    lastRenderSig = sig;

    body.innerHTML = '';
    if (!filtered.length) {
      empty.hidden = false;
      return;
    }
    empty.hidden = true;
    filtered.forEach((e) => {
      const key = keyOf(e);
      const detail = e.detail || '';
      const tr = document.createElement('tr');
      tr.className = 'logs-row' + (detail ? ' has-detail' : '');
      const level = (e.level || 'info').toLowerCase();
      const exit = (e.exit_code !== undefined && e.exit_code !== null) ? ` (exit ${e.exit_code})` : '';
      const appCell = e.app_id
        ? `<a href="/app?id=${esc(e.app_id)}" title="Open app">${esc(String(e.app_id).slice(0, 8))}</a>`
        : '';
      tr.innerHTML =
        `<td class="col-time">${esc(fmtTime(e.ts_us))}</td>` +
        `<td class="col-level"><span class="log-level ${esc(level)}">${esc(level)}</span></td>` +
        `<td class="col-source">${esc(e.source || '')}</td>` +
        `<td class="col-app">${appCell}</td>` +
        `<td class="col-event">${esc(e.event || '')}</td>` +
        `<td class="col-msg">${esc(e.message || '')}${exit}${detail ? ' <span aria-hidden="true">›</span>' : ''}</td>`;
      if (detail) {
        tr.addEventListener('click', () => {
          if (expanded.has(key)) expanded.delete(key); else expanded.add(key);
          render(lastEvents);
        });
      }
      body.appendChild(tr);
      if (detail && expanded.has(key)) {
        const dr = document.createElement('tr');
        dr.className = 'log-detail-row';
        dr.innerHTML = `<td colspan="6"><pre>${esc(detail)}</pre></td>`;
        body.appendChild(dr);
      }
    });
  }

  async function refresh() {
    if (activeAbort) activeAbort.abort();
    activeAbort = new AbortController();
    const params = new URLSearchParams();
    if (sourceSel.value) params.set('source', sourceSel.value);
    const qs = params.toString();
    try {
      const r = await fetch(`/api/logs${qs ? '?' + qs : ''}`, {
        cache: 'no-store',
        signal: activeAbort.signal,
      });
      const data = await r.json();
      lastEvents = Array.isArray(data.events) ? data.events : [];
      render(lastEvents);
    } catch {
      // leave the last good render in place on transient errors / aborts
    }
  }

  function startTimer() {
    stopTimer();
    if (autoChk.checked) timer = setInterval(refresh, 2000);
  }
  function stopTimer() {
    if (timer) { clearInterval(timer); timer = null; }
  }

  levelBar?.querySelectorAll('[data-level]').forEach((btn) => {
    btn.addEventListener('click', () => {
      activeLevel = btn.dataset.level || '';
      levelBar.querySelectorAll('[data-level]').forEach((b) => {
        b.classList.toggle('active', b === btn);
      });
      render(lastEvents);
    });
  });

  searchInput?.addEventListener('input', () => {
    clearTimeout(searchDebounce);
    searchDebounce = setTimeout(() => render(lastEvents), 150);
  });
  sourceSel.addEventListener('change', refresh);
  refreshBtn.addEventListener('click', refresh);
  autoChk.addEventListener('change', startTimer);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) stopTimer(); else { refresh(); startTimer(); }
  });

  refresh();
  startTimer();
})();
