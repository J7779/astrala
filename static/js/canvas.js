// Live preview canvas for code blocks (HTML, SVG, Mermaid, LaTeX).
//
// Security: model output is untrusted and the app holds a signed-in session, so the preview never runs in this
// document. It runs in <iframe sandbox="allow-scripts"> (opaque origin: no cookies, no storage, no parent DOM)
// loaded from /canvas/frame, whose own CSP forbids every network connection, forms and base changes. The code goes
// in with postMessage after the frame says it is ready; messages are accepted only from that frame's window and
// nothing it sends is evaluated. A frame that navigates itself away is torn down.

import { h, icon, put, copyText, downloadText, loadCss } from './core.js';
import { toast, segmented } from './ui.js';

const LANGS = { html: 'html', htm: 'html', xhtml: 'html', svg: 'svg', mermaid: 'mermaid', mmd: 'mermaid', latex: 'latex', tex: 'latex', katex: 'latex', math: 'latex' };
const EXT = { html: 'html', svg: 'svg', mermaid: 'mmd', latex: 'tex' };
const LABEL = { html: 'HTML', svg: 'SVG', mermaid: 'Mermaid', latex: 'LaTeX' };

/** The preview language for a code block's language tag, or null. */
export const previewLang = (lang) => LANGS[String(lang || '').trim().toLowerCase()] || null;

// ------------------------------------------------------------------ code-block buttons
const observed = new WeakSet();
function decorate(root) {
  for (const pre of root.querySelectorAll('pre.code:not([data-cx-canvas])')) {
    const head = pre.querySelector(':scope > .code-head');
    const lang = previewLang(head && head.firstElementChild ? head.firstElementChild.textContent : '');
    pre.dataset.cxCanvas = lang || '-';
    if (!lang || !head) continue;
    const b = h('button.cx-preview-btn', { type: 'button', title: `Preview ${LABEL[lang]}`, 'data-cx-preview': lang }, icon('visibility', 's16'), 'Preview');
    const copy = head.querySelector('[data-copy]');
    if (copy) head.insertBefore(b, copy); else head.append(b);
  }
}

/** Call once on the chat's message container: adds a Preview button to previewable code blocks, also after re-renders. */
export function enhance(container) {
  if (!container || observed.has(container)) return;
  observed.add(container);
  loadCss('/static/css/chatx.css');
  decorate(container);
  let queued = false;
  new MutationObserver(() => {
    if (queued) return;
    queued = true;
    requestAnimationFrame(() => { queued = false; decorate(container); });
  }).observe(container, { childList: true, subtree: true });
  container.addEventListener('click', (e) => {
    const b = e.target.closest && e.target.closest('[data-cx-preview]');
    if (!b || !container.contains(b)) return;
    e.preventDefault();
    const pre = b.closest('pre');
    const code = pre && pre.querySelector(':scope > code');
    if (code) openCanvas({ lang: b.dataset.cxPreview, code: code.textContent, title: `${LABEL[b.dataset.cxPreview]} preview` });
  });
}

// ------------------------------------------------------------------ the panel
let P = null;   // { el, frameBox, codeBox, iframe, lang, code, title, view, ready, loads, onMsg, timer }

const isDark = () => {
  const t = document.documentElement.dataset.theme;
  if (t === 'dark' || t === 'light') return t === 'dark';
  const m = getComputedStyle(document.body).backgroundColor.match(/\d+/g);
  return m ? (0.299 * m[0] + 0.587 * m[1] + 0.114 * m[2]) < 128 : false;
};

function buildPanel() {
  loadCss('/static/css/chatx.css');
  const el = h('aside.cx-canvas', { role: 'dialog', 'aria-label': 'Preview', tabindex: '-1' });
  const titleEl = h('div.cx-canvas-title');
  const seg = segmented([{ value: 'preview', label: 'Preview', icon: 'visibility' }, { value: 'code', label: 'Code', icon: 'code' }], 'preview', (v) => setView(v), 'cx-seg');
  const frameBox = h('div.cx-canvas-frame');
  const codeBox = h('pre.cx-canvas-code', { hidden: true });
  put(el, h('header.cx-canvas-head', titleEl,
    h('div.cx-canvas-tools', seg,
      h('button.icon-btn', { type: 'button', title: 'Reload', 'aria-label': 'Reload preview', onclick: () => reload() }, icon('refresh')),
      h('button.icon-btn', { type: 'button', title: 'Copy code', 'aria-label': 'Copy code', onclick: async () => toast((await copyText(P.code)) ? 'Copied' : 'Could not copy') }, icon('content_copy')),
      h('button.icon-btn', { type: 'button', title: 'Download', 'aria-label': 'Download', onclick: () => downloadText(`preview.${EXT[P.lang] || 'txt'}`, P.code, P.lang === 'html' ? 'text/html' : P.lang === 'svg' ? 'image/svg+xml' : 'text/plain') }, icon('download')),
      h('button.icon-btn', { type: 'button', title: 'Close', 'aria-label': 'Close preview', onclick: () => closeCanvas() }, icon('close')))),
  frameBox, codeBox);
  el.addEventListener('keydown', (e) => { if (e.key === 'Escape') { e.stopPropagation(); closeCanvas(); } });
  document.body.append(el);
  document.body.classList.add('cx-canvas-open');
  const onMsg = (e) => {
    if (!P || !P.iframe || e.source !== P.iframe.contentWindow) return;   // only our frame's window
    const d = e.data;
    if (d && typeof d === 'object' && d.type === 'ready' && !P.ready) { P.ready = true; send(); }
  };
  window.addEventListener('message', onMsg);
  P = { el, titleEl, seg, frameBox, codeBox, iframe: null, ready: false, view: 'preview', onMsg };
}

function setView(v) {
  P.view = v;
  P.frameBox.hidden = v !== 'preview';
  P.codeBox.hidden = v !== 'code';
  P.codeBox.textContent = P.code;
}

function send() {
  if (!P || !P.iframe || !P.ready) return;
  // The frame has an opaque origin, so it cannot be named as the target origin; the content is what the
  // frame is about to show anyway, and the frame is torn down if it ever navigates away (see reload()).
  if (P.lang === 'html' || P.lang === 'svg') P.allowed += 1;   // the frame rewrites its document once: one more load event
  P.iframe.contentWindow.postMessage({ type: 'render', lang: P.lang, code: P.code, dark: isDark() }, '*');
}

function reload() {
  if (!P) return;
  if (P.iframe) P.iframe.remove();
  const f = h('iframe.cx-frame', { sandbox: 'allow-scripts', title: `${LABEL[P.lang] || ''} preview`, referrerpolicy: 'no-referrer', src: '/canvas/frame' });
  P.iframe = f; P.ready = false; P.loads = 0; P.allowed = 1;
  f.addEventListener('load', () => {
    if (P && P.iframe === f && ++P.loads > P.allowed) {   // the previewed page navigated the frame: stop showing it
      f.remove(); P.iframe = null;
      P.frameBox.textContent = '';
      put(P.frameBox, h('div.cx-canvas-note', icon('block'), 'The preview tried to navigate away and was closed. Reload to run it again.'));
    }
  });
  P.frameBox.textContent = '';
  P.frameBox.append(f);
}

/** Open (or replace) the preview panel. */
export function openCanvas({ lang, code, title } = {}) {
  const l = previewLang(lang) || lang;
  if (!EXT[l]) { toast(`Nothing to preview for ${lang || 'this block'}.`); return; }
  if (!P) buildPanel();
  P.lang = l; P.code = String(code ?? ''); P.title = title || `${LABEL[l]} preview`;
  P.titleEl.textContent = P.title;
  P.seg.set('preview'); setView('preview');
  reload();
  P.el.focus();
}

/** New code for the open preview (e.g. while a reply streams). Mermaid and LaTeX re-render in place; HTML and SVG reload the frame (throttled). */
export function updateCanvas(code) {
  if (!P) return;
  P.code = String(code ?? '');
  if (P.view === 'code') P.codeBox.textContent = P.code;
  clearTimeout(P.timer);
  P.timer = setTimeout(() => {
    if (!P) return;
    if ((P.lang === 'mermaid' || P.lang === 'latex') && P.iframe && P.ready) send(); else reload();
  }, 400);
}

export function closeCanvas() {
  if (!P) return;
  clearTimeout(P.timer);
  window.removeEventListener('message', P.onMsg);
  P.el.remove();
  document.body.classList.remove('cx-canvas-open');
  P = null;
}

export const isCanvasOpen = () => !!P;
