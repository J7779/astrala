// Core helpers shared by every page: DOM building, API calls, formatting, a tiny event bus
// and the app-wide state object.

export const $ = (sel, root = document) => root.querySelector(sel);
export const $$ = (sel, root = document) => [...root.querySelectorAll(sel)];
export const esc = (s) => String(s ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

/** h('div.card.outlined', {onclick}, child, ...) */
export function h(spec, attrs, ...kids) {
  if (attrs != null && (typeof attrs !== 'object' || attrs instanceof Node || Array.isArray(attrs))) { kids.unshift(attrs); attrs = null; }
  let id = null;
  const [tag, ...classes] = spec.replace(/#([\w-]+)/, (_, x) => { id = x; return ''; }).split('.');
  const node = document.createElement(tag || 'div');
  if (id) node.id = id;
  if (classes.length) node.className = classes.join(' ');
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v == null || v === false) continue;
    if (k === 'class') node.className += (node.className ? ' ' : '') + v;
    else if (k === 'style' && typeof v === 'object') Object.assign(node.style, v);
    else if (k.startsWith('on') && typeof v === 'function') node.addEventListener(k.slice(2), v);
    else if (k === 'html') node.innerHTML = v;
    else if (k === 'value' || k === 'checked' || k === 'disabled' || k === 'selected' || k === 'hidden' || k === 'open') node[k] = v;
    else if (k === 'dataset') Object.assign(node.dataset, v);
    else node.setAttribute(k, v === true ? '' : v);
  }
  for (const kid of kids.flat(Infinity)) if (kid != null && kid !== false && kid !== '') node.append(kid);
  return node;
}
/** parent.append() that accepts arrays and skips null / false (native append would print them). */
export function put(parent, ...kids) {
  for (const k of kids.flat(Infinity)) if (k != null && k !== false && k !== '') parent.append(k);
  return parent;
}
export const icon = (name, cls = '') => h('span.ms' + (cls ? '.' + cls.split(' ').join('.') : ''), { 'aria-hidden': 'true' }, name);

export class ApiError extends Error {
  constructor(message, status) { super(message); this.status = status; }
}

// Server mode: the page is rendered with the signed-in account's state (see astrala/templates/app.html).
// Cookie-authenticated changes must carry the session's CSRF token, so every same-origin non-GET request gets it.
let ACTIVE_STREAMS = 0;   // answers being streamed into this tab right now (see the idle timeout below)
let LAST_INPUT = Date.now();   // when the person last typed, clicked or scrolled; also set when a streamed answer ends
export const BOOT = (() => { try { return JSON.parse(document.getElementById('bootstrap')?.textContent || '{}'); } catch { return {}; } })();
{
  const csrf = BOOT.me && BOOT.me.csrf;
  if (csrf) {
    // Server mode. Every same-origin request says how long ago the person last typed, clicked or scrolled, so that
    // the page's own polling does not keep an unattended tab signed in (the server enforces the idle timeout).
    const active = () => { LAST_INPUT = Date.now(); };
    for (const ev of ['pointerdown', 'keydown', 'wheel', 'touchstart']) window.addEventListener(ev, active, { capture: true, passive: true });
    // An agent answering in this tab counts as activity (unless the administrator turned that off), so a long run
    // is not cut off and its approval prompts still work; the countdown starts when the run ends.
    const whileRunning = !BOOT.config || BOOT.config.session_active_while_running !== false;
    const idleSeconds = () => (whileRunning && ACTIVE_STREAMS > 0 ? 0 : Math.max(0, Math.floor((Date.now() - LAST_INPUT) / 1000)));
    const plain = window.fetch.bind(window);
    window.fetch = (input, init = {}) => {
      const method = (init.method || 'GET').toUpperCase();
      const url = typeof input === 'string' ? input : input.url;
      if (url.startsWith('/') || url.startsWith(location.origin)) {
        const extra = { 'X-Astrala-Idle': String(idleSeconds()) };
        if (method !== 'GET' && method !== 'HEAD') extra['X-CSRF-Token'] = csrf;
        init = { ...init, headers: { ...(init.headers || {}), ...extra } };
      }
      return plain(input, init);
    };
    // Idle timeout: a notice two minutes before, then the sign-in page. Any input before that keeps the session.
    const limit = ((BOOT.config && BOOT.config.session_idle_minutes) || 0) * 60;
    if (limit > 0) {
      let notice = null;
      let lastBeat = Date.now();
      const tick = () => {
        // A long answer is one request: tell the server once a minute that this tab is still in use.
        if (whileRunning && ACTIVE_STREAMS > 0 && Date.now() - lastBeat >= 60000) {
          lastBeat = Date.now();
          plain('/api/me', { headers: { 'X-Astrala-Idle': '0' } }).catch(() => {});
        }
        const idle = idleSeconds();
        if (idle >= limit && ACTIVE_STREAMS > 0) return;   // let a running answer finish on screen; the server session still ends
        if (idle >= limit) {      // end the session on the server too, so reloading the page cannot revive it
          clearInterval(timer);
          plain('/auth/logout', { method: 'POST', headers: { 'X-CSRF-Token': csrf } }).catch(() => {}).finally(() => { location.href = '/login?notice=idle'; });
          return;
        }
        const warnAt = Math.max(limit - 120, Math.floor(limit / 2));
        if (idle >= warnAt && !notice) {
          notice = document.createElement('div');
          notice.className = 'idle-notice'; notice.setAttribute('role', 'status');
          notice.textContent = 'You will be signed out soon because nothing has happened for a while. Press a key or click to stay signed in.';
          document.body.appendChild(notice);
        } else if (idle < warnAt && notice) {
          notice.remove(); notice = null;
          plain('/api/me', { headers: { 'X-Astrala-Idle': '0' } }).catch(() => {});   // tell the server right away
        }
      };
      const timer = setInterval(tick, 5000);
    }
  }
  const me = BOOT.me || {};
  if (BOOT.config && BOOT.config.mode === 'server') {
    // Show only what this role can use (the server enforces it either way), and offer sign-out.
    const ready = () => {
      const hide = (page) => document.querySelector(`.rail-item[data-page="${page}"]`)?.setAttribute('hidden', '');
      if (!me.is_admin) { hide('models'); hide('workbench'); }
      else document.querySelector('.rail-item[data-page="admin"]')?.removeAttribute('hidden');
      // Agents stays visible for every role: accounts with the user role see the agents shared with them (Talk only).
      const end = document.querySelector('.rail-end');
      if (end && !document.getElementById('rail-logout')) {
        const b = document.createElement('button');
        b.className = 'icon-btn'; b.id = 'rail-logout'; b.title = `Sign out ${me.email || ''}`.trim();
        const i = document.createElement('span'); i.className = 'ms'; i.textContent = 'logout'; b.append(i);
        b.addEventListener('click', async () => { try { await fetch('/auth/logout', { method: 'POST' }); } finally { location.href = '/login'; } });
        end.append(b);
      }
    };
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', ready); else ready();
  }
}

/** The sign-in page, saying why when the session ended because nobody was at the keyboard. */
function signInUrl() {
  const limit = ((BOOT.config && BOOT.config.session_idle_minutes) || 0) * 60;
  // The server records activity at most once a minute, so its clock can run up to a minute ahead of this one.
  return limit > 0 && (Date.now() - LAST_INPUT) / 1000 >= limit - Math.min(75, limit / 2) ? '/login?notice=idle' : '/login';
}

export async function api(path, method = 'GET', body) {
  let r;
  try {
    r = await fetch(path, {
      method,
      headers: body !== undefined ? { 'Content-Type': 'application/json' } : {},
      body: body !== undefined ? JSON.stringify(body) : undefined,
    });
  } catch (e) {
    throw new ApiError('Could not reach the Astrala server.', 0);
  }
  if (r.status === 401 && BOOT.config && BOOT.config.mode === 'server') { location.href = signInUrl(); throw new ApiError('Signed out.', 401); }
  if (!r.ok) {
    let msg = r.statusText || `HTTP ${r.status}`;
    try { const j = await r.json(); msg = j.detail || j.error || msg; } catch {}
    throw new ApiError(typeof msg === 'string' ? msg : JSON.stringify(msg), r.status);
  }
  return r.json();
}

/** POST and read a server-sent event stream, calling onEvent for each JSON event. */
export async function stream(path, body, onEvent, signal) {
  const resp = await fetch(path, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body), signal });
  if (!resp.ok) {
    let msg = `Server returned ${resp.status}`;
    try { const j = await resp.json(); msg = j.detail || j.error || msg; } catch {}
    throw new ApiError(msg, resp.status);
  }
  const reader = resp.body.getReader();
  const dec = new TextDecoder();
  let buf = '';
  ACTIVE_STREAMS += 1;
  try {
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      buf += dec.decode(value, { stream: true });
      let i;
      while ((i = buf.indexOf('\n\n')) >= 0) {
        const line = buf.slice(0, i);
        buf = buf.slice(i + 2);
        if (line.startsWith('data: ')) {
          let ev;
          try { ev = JSON.parse(line.slice(6)); } catch { continue; }
          onEvent(ev);
        }
      }
    }
  } finally {
    ACTIVE_STREAMS -= 1;
    LAST_INPUT = Math.max(LAST_INPUT, Date.now() - 1000);   // the idle countdown starts when the answer ends
  }
}

export const uid = () => (Date.now().toString(36) + Math.random().toString(36).slice(2, 10));
export const strip = (obj) => JSON.parse(JSON.stringify(obj, (k, v) => (k.startsWith('_') ? undefined : v)));
export const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));
export const debounce = (fn, ms = 250) => { let t; return (...a) => { clearTimeout(t); t = setTimeout(() => fn(...a), ms); }; };

// ---- formatting
export const num = (n) => (n == null ? '–' : Number(n).toLocaleString());
export function compact(n) {
  if (n == null) return '–';
  const a = Math.abs(n);
  if (a >= 1e9) return (n / 1e9).toFixed(a >= 1e10 ? 0 : 1) + 'B';
  if (a >= 1e6) return (n / 1e6).toFixed(a >= 1e7 ? 0 : 1) + 'M';
  if (a >= 1e4) return (n / 1e3).toFixed(a >= 1e5 ? 0 : 1) + 'k';
  if (a >= 1e3) return (n / 1e3).toFixed(1) + 'k';
  return String(Math.round(n * 10) / 10);
}
export function bytes(b) {
  if (b == null) return '–';
  if (b >= 1e9) return (b / 1e9).toFixed(b >= 1e10 ? 1 : 2) + ' GB';
  if (b >= 1e6) return (b / 1e6).toFixed(b >= 1e8 ? 0 : 1) + ' MB';
  if (b >= 1e3) return (b / 1e3).toFixed(0) + ' kB';
  return b + ' B';
}
export function duration(s) {
  if (s == null) return '–';
  if (s < 1) return Math.round(s * 1000) + ' ms';
  if (s < 60) return (s < 10 ? s.toFixed(1) : Math.round(s)) + ' s';
  const m = Math.floor(s / 60);
  if (m < 60) return `${m} min ${Math.round(s % 60)} s`;
  return `${Math.floor(m / 60)} h ${m % 60} min`;
}
export function ago(ts) {
  if (!ts) return '';
  const s = Date.now() / 1000 - ts;
  if (s < 60) return 'just now';
  if (s < 3600) return `${Math.floor(s / 60)} min ago`;
  if (s < 86400) return `${Math.floor(s / 3600)} h ago`;
  if (s < 7 * 86400) return `${Math.floor(s / 86400)} d ago`;
  return new Date(ts * 1000).toLocaleDateString(undefined, { month: 'short', day: 'numeric' });
}
export const dateTime = (ts) => new Date(ts * 1000).toLocaleString(undefined, { month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit' });
export const shortModel = (id) => {
  if (!id) return 'No model';
  const name = id.includes('::') ? id.split('::').slice(1).join('::') : id;
  return name.split('/').pop();
};
export const providerOf = (id) => (id && id.includes('::') ? id.split('::')[0] : '');
/** A context window as a short label: 8192 → 8k, 128000 → 128k, 1048576 → 1M. */
export function ctxShort(n) {
  if (!n) return '';
  const unit = (big, bin) => (n % big === 0 || n % bin ? n / big : n / bin);
  return n >= 1e6 ? `${+unit(1e6, 1048576).toFixed(1)}M` : n >= 1000 ? `${Math.round(unit(1000, 1024))}k` : String(n);
}

// ---- reasoning, by what the model can do (mirrors modelinfo.reasoning_params on the server)
const EFFORTS = ['none', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max'];
const EFFORT_NAMES = { none: 'Off', minimal: 'Minimal', low: 'Low', medium: 'Medium', high: 'High', xhigh: 'Extra high', max: 'Max' };
const EFFORT_SUBS = { minimal: 'Barely think', low: 'Think briefly', medium: 'Balance speed and thought', high: 'Think it through', xhigh: 'Think at length', max: 'Longest reasoning the model supports' };
// What a chat or setting may hold (kReasoningSettings on the server), and the other spellings it reads.
const APP_EFFORTS = ['off', 'low', 'medium', 'high', 'xhigh', 'max'];
const EFFORT_ALIASES = { off: 'none', none: 'none', false: 'none', 0: 'none', on: 'high', true: 'high' };
const effortOf = (v) => { const s = String(v || 'high').trim().toLowerCase(); return EFFORT_ALIASES[s] || (EFFORTS.includes(s) ? s : 'medium'); };
/** What the reasoning control offers for a model's `capabilities`.
 *  kind: 'free' (nothing known: the usual efforts) | 'none' | 'toggle' | 'effort' | 'always';
 *  options: [{value, label, sub, disabled}], off first, then every level the model has, as the app's
 *  off/low/medium/high/xhigh/max; label(value) and on(value) describe a chat's setting. */
export function reasoningFor(caps) {
  const r = (caps && caps.reasoning) || {};
  const ev = r.evidence ? ` (${r.evidence})` : '';
  const fixed = (kind, text, on, why) => ({ kind, options: [], why, label: () => text, on: () => on });
  if (!r.supported && r.known) return fixed('none', 'Not supported', false, `This model does not support reasoning${ev}.`);
  if (r.supported && r.mode === 'always') return fixed('always', 'Always on', true, `This model always reasons; it cannot be switched off${ev}.`);
  if (r.supported && r.mode === 'toggle') {
    return { kind: 'toggle', why: `This model can only switch reasoning on or off${ev}.`, label: (v) => (effortOf(v) === 'none' ? 'Off' : 'On'), on: (v) => effortOf(v) !== 'none',
      options: [{ value: 'off', label: 'Off', sub: 'Answer directly' }, { value: 'high', label: 'On', sub: 'Think before answering' }] };
  }
  if (r.supported && r.mode === 'effort') {
    const rank = (lv) => EFFORTS.indexOf(lv);
    let avail = (r.levels || []).filter((lv) => rank(lv) > 0).sort((a, b) => rank(a) - rank(b));
    if (!avail.length) avail = ['low', 'medium', 'high'];
    // "xhigh" was the highest setting before "max": it stays the most a model has.
    const near = (req) => (avail.includes(req) ? req : req === 'xhigh' && avail.includes('max') ? 'max' : avail.reduce((best, lv) => (Math.abs(rank(lv) - rank(req)) < Math.abs(rank(best) - rank(req)) ? lv : best)));
    const canOff = (r.levels || []).includes('none');
    const level = (v) => { const req = effortOf(v); return req === 'none' ? (canOff ? 'none' : near(avail.includes('minimal') ? 'minimal' : 'low')) : near(req); };
    const options = [{ value: 'off', label: 'Off', sub: canOff ? 'Answer directly' : `This model cannot turn reasoning off; its lowest level is ${EFFORT_NAMES[level('off')]}.`, disabled: !canOff }];
    for (const lv of avail) {
      // "minimal" is not a setting of its own: offered through the setting that reaches it, if one does.
      const value = APP_EFFORTS.includes(lv) ? lv : APP_EFFORTS.slice(1).find((v) => level(v) === lv);
      if (value) options.push({ value, label: EFFORT_NAMES[lv], sub: EFFORT_SUBS[lv] });
    }
    return { kind: 'effort', canOff, options, why: `Levels this model has: ${[...(canOff ? ['off'] : []), ...avail].join(', ')}${ev}.`, label: (v) => EFFORT_NAMES[level(v)], on: (v) => level(v) !== 'none' };
  }
  const free = [{ value: 'off', label: 'Off', sub: 'Answer directly' },
    ...APP_EFFORTS.slice(1, -1).map((value) => ({ value, label: EFFORT_NAMES[value], sub: EFFORT_SUBS[value] }))];   // "max": only models known to have it
  return { kind: 'free', options: free, label: (v) => EFFORT_NAMES[effortOf(v)], on: (v) => effortOf(v) !== 'none' };
}

// ---- event bus + state
const listeners = new Map();
export const on = (name, fn) => { (listeners.get(name) || listeners.set(name, new Set()).get(name)).add(fn); return () => listeners.get(name).delete(fn); };
export const emit = (name, data) => { for (const fn of listeners.get(name) || []) { try { fn(data); } catch (e) { console.error(e); } } };

// status: the model of the open chat (statusModel), from /api/status?model=; loaded: what is in memory right now.
export const S = {
  status: {}, settings: {}, models: [], providers: [], agents: [], tools: [], subagents: [], loaded: [],
  modelDefault: null, statusModel: null, page: 'chat', agentMeta: {},
};

export async function refreshModels(force = false) {
  const r = await api('/api/models' + (force ? '?refresh=1' : ''));
  S.models = r.models; S.providers = r.providers; S.modelDefault = r.default || null; S.loaded = r.loaded || [];
  emit('models');
  return r;
}
export const modelOf = (id) => S.models.find((m) => m.id === id) || null;
export const capsOf = (id) => (modelOf(id) || {}).capabilities || null;
const usable = (m) => !!m && !m.embedding && !m.missing;
/** The model a new chat starts with: the one saved in Settings, else the server's, else the first usable model. */
export function defaultModel() {
  for (const id of [S.settings.default_model, S.modelDefault]) if (id && usable(modelOf(id))) return id;
  return (S.models.find(usable) || {}).id || null;
}
export async function refreshAgents() {
  const r = await api('/api/agents');
  S.agents = r.agents; S.agentMeta = { icons: r.icons, colors: r.colors, toolTemplate: r.tool_template };
  emit('agents');
  return r;
}
let settingsTimer = 0; let pendingPatch = null;
export function patchSettings(patch, immediate = false) {
  Object.assign(S.settings, patch);
  pendingPatch = Object.assign(pendingPatch || {}, patch);
  clearTimeout(settingsTimer);
  const flush = async () => {
    const p = pendingPatch; pendingPatch = null;
    try { Object.assign(S.settings, await api('/api/settings', 'PUT', p)); } catch (e) { console.error(e); }
    emit('settings');
  };
  if (immediate) return flush();
  settingsTimer = setTimeout(flush, 350);
}

export function downloadUrl(url) {
  const a = h('a', { href: url, download: '' });
  document.body.append(a); a.click(); a.remove();
}
export function downloadText(name, text, type = 'text/plain') {
  const url = URL.createObjectURL(new Blob([text], { type }));
  const a = h('a', { href: url, download: name });
  document.body.append(a); a.click(); a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 2000);
}
export async function copyText(text) {
  try { await navigator.clipboard.writeText(text); return true; } catch {
    const ta = h('textarea', { style: { position: 'fixed', opacity: 0 } }, text);
    document.body.append(ta); ta.select();
    let ok = false;
    try { ok = document.execCommand('copy'); } catch {}
    ta.remove();
    return ok;
  }
}
export const isMac = /Mac|iPhone|iPad/.test(navigator.platform || navigator.userAgent);
export const modKey = isMac ? '⌘' : 'Ctrl';

/** Load a stylesheet once (pages and feature modules bring their own CSS file). */
const cssLoaded = new Set();
export function loadCss(href) {
  if (cssLoaded.has(href)) return;
  cssLoaded.add(href);
  const l = document.createElement('link'); l.rel = 'stylesheet'; l.href = href; document.head.append(l);
}
