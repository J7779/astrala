// Shared by the Workbench modules: the page state, request URLs, code and diff rendering, and the two ways to the
// model (a question in a dialog, or text placed in a new chat). workbench.js fills in `view` when it mounts.

import { h, stream, put, emit, defaultModel, copyText } from '../../core.js';
import { toast, dialog } from '../../ui.js';
import { md } from '../../md.js';
import { go } from '../../app.js';

export const W = { roots: [], root: null, tab: 'files', features: {}, mode: 'ask', open: null, gitSel: null, review: { session: '', view: 'unified' } };
/** The page around a tab: `redraw()` draws the open tab again, `openTab(id)` switches. */
export const view = { redraw: () => {}, openTab: () => {} };

const enc = encodeURIComponent;
export const q = (path, params) => path + '?' + Object.entries(params).filter(([, v]) => v !== undefined && v !== null && v !== '').map(([k, v]) => `${k}=${enc(v)}`).join('&');
export const rootPath = () => (W.roots.find((r) => r.id === W.root) || {}).path || '';

const LANG = { python: 'py', js: 'js', ts: 'ts', sh: 'sh', yaml: 'yaml', toml: 'toml', ruby: 'rb', make: 'make', dockerfile: 'dockerfile', sql: 'sql', ini: 'ini', perl: 'perl', r: 'r' };

export function highlighted(text, lang) {
  // The app's own highlighter (md.js) through a fenced block; plain text when that is not safe or too large.
  const code = h('code.wb-src');
  if (text.length > 300000 || text.includes('```')) { code.textContent = text; return code; }
  const tpl = document.createElement('template');
  tpl.innerHTML = md('```' + (LANG[lang] || lang || 'text') + '\n' + text + '\n```');
  const c = tpl.content.querySelector('code');
  if (c) code.innerHTML = c.innerHTML; else code.textContent = text;
  return code;
}

export function diffLines(lines) {
  const box = h('div.wb-diff');
  for (const l of lines) {
    const t = l[0];
    const cls = t === '+' ? 'df-a' : t === '-' ? 'df-d' : t === '\\' ? 'wb-nonl' : 'df-n';
    put(box, h('span.' + cls, l.replace(/\r$/, '') || ' '));
  }
  return box;
}

export async function sendToChat(text) {
  go('/chat');
  for (let i = 0; i < 40; i++) {
    const ta = document.getElementById('composer-input');
    if (ta) {
      emit('new-chat');
      await new Promise((r) => setTimeout(r, 50));
      ta.value = text;
      ta.dispatchEvent(new Event('input', { bubbles: true }));
      ta.focus();
      toast('Added to a new chat: review it and press Enter to send.');
      return;
    }
    await new Promise((r) => setTimeout(r, 100));
  }
  copyText(text);
  toast('Copied to the clipboard: paste it into a chat.');
}

export function askModel(title, payload) {
  const out = h('div.md.wb-ask', h('span.muted', 'Thinking…'));
  let text = '';
  const ctl = new AbortController();
  const d = dialog({ title, iconName: 'auto_awesome', body: out, size: 'wide', onClose: () => ctl.abort(), actions: [{ label: 'Close', run: (x) => x.close() }] });
  stream('/api/devtools/ask', { ...payload, model: defaultModel() }, (ev) => {
    if (ev.type === 'text') { text += ev.text; out.innerHTML = md(text); }
    else if (ev.type === 'error') { out.textContent = ev.message; }
  }, ctl.signal).catch((e) => { if (e.name !== 'AbortError') out.textContent = e.message; });
  return d;
}
