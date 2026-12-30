// Rendering of chat messages: user bubbles, assistant replies (thinking, Markdown, tool cards,
// nested subagent transcripts, diffs, sources, per-reply metrics). Each assistant message keeps
// its DOM and patches only what changed, so streaming stays cheap.

import { h, icon, S, num, duration, copyText, api, put } from '../core.js';
import { md, StreamRenderer, highlightDiff } from '../md.js';
import { toast, toastError } from '../ui.js';
import { audioPlayers } from '../audio-input.js';   // audioin

const TOOL_ICONS = { read_file: 'description', write_file: 'edit_note', edit_file: 'edit', list_directory: 'folder_open', glob: 'manage_search',
  grep: 'search', run_command: 'terminal', web_search: 'travel_explore', web_fetch: 'public', todo_write: 'checklist', delegate: 'account_tree',
  knowledge_search: 'menu_book' };
export const toolInfo = (name) => S.tools.find((t) => t.name === name);

export function toolTitle(name) {
  const info = toolInfo(name);
  if (name === 'knowledge_search') return 'Knowledge search';
  if (info) return info.source === 'built-in' ? info.label : `${info.label} · ${info.source}`;
  if (name.startsWith('mcp__')) return name.split('__').slice(2).join('__') + ' · ' + name.split('__')[1];
  return name;
}
function toolSummary(call) {
  const a = call.arguments || {};
  if (call.name === 'delegate') return `${a.agent || ''}: ${String(a.task || '').replace(/\s+/g, ' ').slice(0, 140)}`;
  if (call.name === 'todo_write') return `${(a.todos || []).length} item${(a.todos || []).length === 1 ? '' : 's'}`;
  const pick = a.command ?? a.path ?? a.query ?? a.url ?? a.pattern ?? Object.values(a).find((v) => typeof v === 'string');
  return pick == null ? '' : String(pick).replace(/\s+/g, ' ').slice(0, 160);
}
function formatArgs(args) {
  const entries = Object.entries(args || {});
  if (!entries.length) return '(no arguments)';
  return entries.map(([k, v]) => (typeof v !== 'string' ? `${k}: ${JSON.stringify(v, null, 1)}` : v.includes('\n') ? `${k}:\n${v}` : `${k}: ${v}`)).join('\n');
}

export function statsLine(s) {
  if (!s) return [];
  const bits = [];
  if (s.tps) bits.push(['speed', `${s.tps} tok/s`, 'Generation speed']);
  if (s.ttft != null) bits.push(['timer', `${duration(s.ttft)} to first token`, 'Time to first token']);
  if (s.prompt_tokens != null) bits.push(['login', `${num(s.prompt_tokens)} in${s.cached_tokens ? ` (${num(s.cached_tokens)} cached)` : ''}`, 'Prompt tokens']);
  if (s.output_tokens != null) bits.push(['logout', `${num(s.output_tokens)} out`, 'Output tokens']);
  if (s.elapsed != null) bits.push(['schedule', duration(s.elapsed), 'Wall time']);
  if (s.context_used && s.context_size) bits.push(['data_usage', `${((100 * s.context_used) / s.context_size).toFixed(s.context_used / s.context_size < 0.1 ? 1 : 0)}% context`, `${num(s.context_used)} of ${num(s.context_size)} tokens`]);
  if (s.memory_gb) bits.push(['memory', `${s.memory_gb} GB`, 'Model memory']);
  return bits;
}

/** One assistant message. `ctx` supplies callbacks: {decide(callId, decision), results(), isLast(m), regenerate(), nested} */
export class AssistantView {
  constructor(m, ctx) {
    this.m = m; this.ctx = ctx;
    this.root = h('div.msg.assistant' + (ctx.nested ? '.nested' : ''));
    this.thinkWrap = null; this.contentEl = null; this.renderer = null; this.cards = new Map();
    this.toolsEl = h('div.tools'); this.metaEl = h('div.meta'); this.sourcesEl = null; this.topicEl = null;
    this.shownThink = 0; this.shownContent = -1; this.cardKeys = new Map();
    put(this.root, this.toolsEl, this.metaEl);
    this.update();
  }

  update() {
    const m = this.m; const live = !!m._live;
    const calls = m.tool_calls || [];
    // topic badge
    if (m.topic && !this.topicEl) {
      this.topicEl = h('div.chip.small.static.tonal', icon('topic'), `Topic: ${m.topic}`);
      this.root.prepend(this.topicEl);
    }
    // thinking
    if (m.reasoning_content) {
      if (!this.thinkWrap) this._buildThinking();
      const thinkingNow = live && !m.content && !calls.length;
      this.thinkWrap.classList.toggle('live', thinkingNow);
      const secs = m.think_seconds != null ? m.think_seconds : (m._thinkStart ? (performance.now() - m._thinkStart) / 1000 : null);
      this.thinkLabel.textContent = thinkingNow ? 'Thinking' : `Thought${secs != null ? ` for ${duration(secs)}` : ''}`;
      if (m.reasoning_content.length !== this.shownThink) {
        if (m.reasoning_content.length > this.shownThink && this.shownThink > 0) put(this.thinkBody, m.reasoning_content.slice(this.shownThink));
        else this.thinkBody.textContent = m.reasoning_content;
        this.shownThink = m.reasoning_content.length;
        if (this.thinkWrap.classList.contains('open') && thinkingNow) this.thinkBody.scrollTop = this.thinkBody.scrollHeight;
      }
    }
    // content
    if (m.content) {
      if (!this.contentEl) {
        this.contentEl = h('div.content');
        this.root.insertBefore(this.contentEl, this.toolsEl);
        this.renderer = new StreamRenderer(this.contentEl, { cite: (n) => this._cite(n) });
      }
      const key = m.content.length + (live ? 0 : 1e9);
      if (key !== this.shownContent) { this.renderer.update(m.content, !live); this.shownContent = key; }
      this.root.classList.remove('waiting');
    } else if (live && !m.reasoning_content && !calls.length) {
      this.root.classList.add('waiting');
    } else this.root.classList.remove('waiting');
    // queued / loading note while the reply has not started
    const wait = (live && this.root.classList.contains('waiting') && m._wait) || '';
    if (wait !== (this.shownWait || '')) {
      if (!this.waitEl) { this.waitEl = h('div.wait-note', h('span.spinner.small'), h('span')); this.root.prepend(this.waitEl); }
      this.waitEl.lastChild.textContent = wait; this.waitEl.hidden = !wait;
      this.root.classList.toggle('noted', !!wait);
      this.shownWait = wait;
    }
    // tool cards
    const results = this.ctx.results();
    for (const call of calls) {
      const result = results.get(call.id);
      const pending = m._perm && m._perm[call.id];
      const running = m._running && m._running[call.id];
      const state = result ? (result.is_error ? 'error' : 'ok') : pending ? 'pending' : running ? 'running' : live || this.ctx.liveParent ? 'queued' : 'stopped';
      const subLen = (call.sub || []).length;
      const key = `${state}|${result ? result.content.length : 0}|${result && result.meta && result.meta.undone ? 1 : 0}`;
      let card = this.cards.get(call.id);
      if (!card) {
        card = new ToolCard(call, this);
        this.cards.set(call.id, card);
        put(this.toolsEl, card.root);
      }
      if (this.cardKeys.get(call.id) !== key) { card.update(state, result, pending); this.cardKeys.set(call.id, key); }
      if (subLen || call.sub) card.updateSub(live || state === 'running' || state === 'pending');
    }
    // sources
    if (m.sources && m.sources.length && (!this.sourcesEl || this.sourcesEl.dataset.n !== String(m.sources.length))) {
      const el = h('div.sources', { dataset: { n: m.sources.length } }, h('span.label-s.muted', 'SOURCES'),
        m.sources.map((s) => h('button.chip.small', { title: s.snippet, onclick: () => this._showSource(s) }, h('b', String(s.n)), h('span.t', `${s.title || 'source'}${s.locator ? ' · ' + s.locator : ''}`))));
      if (this.sourcesEl) this.sourcesEl.replaceWith(el); else this.root.insertBefore(el, this.metaEl);
      this.sourcesEl = el;
    }
    // generated pictures (`/image` replies)
    if ((m.pictures || []).length && (!this.picsEl || this.picsEl.dataset.n !== String(m.pictures.length))) {
      const el = pictures(m.pictures);
      el.dataset.n = m.pictures.length;
      if (this.picsEl) this.picsEl.replaceWith(el); else this.root.insertBefore(el, this.toolsEl);
      this.picsEl = el;
    }
    // meta row
    this._meta(live);
  }

  _cite(n) {
    const s = (this.m.sources || []).find((x) => x.n === n);
    return s ? `${s.title || 'source'}${s.locator ? ' · ' + s.locator : ''}` : null;
  }
  _showSource(s) {
    import('../ui.js').then(({ dialog }) => dialog({ title: `[${s.n}] ${s.title || 'Source'}`, iconName: 'menu_book',
      body: h('div.col', s.locator ? h('div.label-m.muted', s.locator) : null, h('pre.plain', s.snippet + (s.snippet.length >= 500 ? '…' : '')), s.ref ? h('div.body-s.muted.mono', s.ref) : null,
        h('div.body-s.muted', `Relevance ${(s.score * 100).toFixed(0)}%`)), actions: [{ label: 'Close' }] }));
  }

  _buildThinking() {
    this.thinkLabel = h('span.think-label');
    this.thinkBody = h('div.think-body');
    const head = h('button.think-head', { 'aria-expanded': 'false', title: 'Show the model’s reasoning',
      onclick: () => {
        const open = !this.thinkWrap.classList.contains('open');
        this.thinkWrap.classList.toggle('open', open);
        this.m._thinkOpen = open;
        head.setAttribute('aria-expanded', open);
        if (open) this.thinkBody.scrollTop = this.thinkBody.scrollHeight;
      } },
      h('span.star-ind', h('i'), h('i')), this.thinkLabel, icon('expand_more', 's20 chev'));
    this.thinkWrap = h('div.thinking' + (this.m._thinkOpen ? '.open' : ''), head, this.thinkBody);
    this.root.insertBefore(this.thinkWrap, this.topicEl ? this.topicEl.nextSibling : this.root.firstChild);
  }

  _meta(live) {
    const m = this.m;
    const busy = !!(this.ctx.busy && this.ctx.busy());
    const key = `${live}|${m.stats ? m.stats.output_tokens : ''}|${this.ctx.isLast(m)}|${!!m.content}|${busy}|${this.ctx.metaKey ? this.ctx.metaKey(m) : ''}`;
    if (key === this.metaKey) return;
    this.metaKey = key;
    this.metaEl.textContent = '';
    if (live || this.ctx.nested) {
      if (this.ctx.nested && m.stats && m.stats.output_tokens) put(this.metaEl, h('span.stat.adv-only', `${num(m.stats.output_tokens)} tok · ${m.stats.tps || 0} tok/s`));
      return;
    }
    const bits = statsLine(m.stats);
    if (bits.length) put(this.metaEl, h('div.stats.adv-only', bits.map(([, text, title]) => h('span.stat', { title }, text))));
    const actions = h('div.actions');
    if (m.content) put(actions, h('button.icon-btn.small', { title: 'Copy reply', onclick: async () => { if (await copyText(m.content)) toast('Copied'); } }, icon('content_copy')));
    if (this.ctx.isLast(m) && this.ctx.regenerate && !busy) put(actions, h('button.icon-btn.small', { title: 'Regenerate (keeps this reply as a branch)', onclick: () => this.ctx.regenerate() }, icon('refresh')));
    if (this.ctx.extraActions) put(actions, this.ctx.extraActions(m));
    if (m.edited) put(this.metaEl, h('span.chip.small.static.tonal', { title: 'This reply was edited by hand' }, icon('edit', 's16'), 'Edited'));
    if (actions.children.length) put(this.metaEl, actions);
    if (this.ctx.after) put(this.metaEl, this.ctx.after(m));
  }
}

class ToolCard {
  constructor(call, view) {
    this.call = call; this.view = view; this.open = false; this.userToggled = false;
    this.stateEl = h('span.t-state');
    this.argEl = h('span.t-arg');
    this.head = h('button.tool-head', { onclick: () => { this.userToggled = true; this.setOpen(!this.open); } },
      icon(TOOL_ICONS[call.name] || (call.name.startsWith('mcp__') ? 'extension' : 'build'), 's20'), h('span.t-name', toolTitle(call.name)), this.argEl, this.stateEl, icon('expand_more', 's20 chev'));
    this.inEl = h('div.tb-in'); this.subHolder = h('div.tb-sub'); this.outEl = h('div.tb-out');
    this.body = h('div.tool-body', { hidden: true }, this.inEl, this.subHolder, this.outEl);
    this.permEl = h('div.perm', { hidden: true });
    this.subEl = null;
    this.root = h('div.tool', this.head, this.permEl, this.body);
  }
  setOpen(open) {
    this.open = open;
    this.root.classList.toggle('open', open);
    this.body.hidden = !open;
    if (open) this.renderBody();
  }
  update(state, result, pending) {
    this.state = state; this.result = result;
    const label = { ok: 'Done', error: 'Failed', pending: 'Needs approval', running: 'Running', queued: 'Queued', stopped: 'Interrupted' }[state];
    this.root.className = `tool ${state}${this.open ? ' open' : ''}`;
    this.argEl.textContent = toolSummary(this.call);
    this.stateEl.textContent = '';
    if (state === 'running') put(this.stateEl, h('span.spinner.small'));
    put(this.stateEl, label);
    const meta = result && result.meta;
    if (meta && meta.diff && !this.diffChip) {
      this.diffChip = h('span.t-diff', h('span.add', `+${meta.added}`), h('span.del', `−${meta.removed}`));
      this.head.insertBefore(this.diffChip, this.stateEl);
    }
    // approval bar
    this.permEl.hidden = !pending;
    if (pending && !this.permEl.children.length) {
      const decide = (d) => { this.permEl.hidden = true; this.view.ctx.decide(this.call.id, d, this.view.m); };
      const title = toolTitle(this.call.name);
      put(this.permEl, h('span.grow', icon('shield', 's20'), h('span', `Allow ${title}?`)),
        h('button.btn.small.filled', { onclick: () => decide('allow') }, 'Allow'),
        // some tools ask every time (the server never remembers an "always" for them): no such button then
        (this.view.m._permOnce && this.view.m._permOnce[this.call.id]) ? h('span.muted.small', 'Asks every time') :
          h('button.btn.small.tonal', { onclick: () => decide('always'), title: `Do not ask again for ${title} in this chat` }, 'Always in this chat'),
        // permission rules: the server may suggest rules ("allow and remember") for this call
        Array.isArray(pending) ? pending.filter((s) => s && s.rule).map((s) => h('button.btn.small.tonal.perm-rule', { title: `Allow and remember the rule ${typeof s.rule === 'string' ? s.rule : JSON.stringify(s.rule)}`,
          onclick: () => { this.permEl.hidden = true; this.view.ctx.decide(this.call.id, 'allow', this.view.m, s.rule); } }, s.label || 'Always allow')) : null,
        h('button.btn.small.text.danger', { onclick: () => decide('deny') }, 'Deny'));
      if (!this.userToggled) this.setOpen(true);
    }
    if (!pending) this.permEl.textContent = '';
    if (state === 'ok' && !this.userToggled && this.open && this.call.name !== 'delegate' && !(meta && meta.diff)) this.setOpen(false);
    if (meta && meta.diff && state === 'ok' && !this.userToggled && !this.open) this.setOpen(true);
    // pictures from generate_image stay visible while the card is collapsed
    if (meta && Array.isArray(meta.images) && meta.images.length && !this.picsEl) {
      this.picsEl = pictures(meta.images);
      this.root.append(this.picsEl);
    }
    if (this.open) this.renderBody();
  }
  renderBody() {
    const result = this.result; const call = this.call;
    const meta = result && result.meta;
    this.inEl.textContent = ''; this.outEl.textContent = '';
    if (call.name === 'todo_write') {
      put(this.inEl, h('ul.todos', (call.arguments.todos || []).map((t) => h('li.' + (t.status || 'pending'), icon(t.status === 'completed' ? 'task_alt' : t.status === 'in_progress' ? 'pending' : 'radio_button_unchecked', 's18'), t.content))));
    } else if (call.name === 'delegate') {
      put(this.inEl, h('div.lbl', `Task for ${call.arguments.agent || 'subagent'}`), h('pre', String(call.arguments.task || '')));
    } else {
      put(this.inEl, h('div.lbl', 'Input'), h('pre', formatArgs(call.arguments)));
    }
    if (meta && meta.diff) {
      const undo = h('button.btn.small.text', { disabled: meta.undone || !meta.checkpoint, onclick: () => this.undo(meta, undo) }, icon('undo'), meta.undone ? 'Undone' : 'Undo this change');
      put(this.outEl, h('div.lbl.row', h('span.grow', `${meta.created ? 'Created' : 'Changed'} ${meta.path}`), meta.checkpoint ? undo : null),
        h('pre.diff', { html: highlightDiff(meta.diff) }));
    } else if (result) {
      put(this.outEl, h('div.lbl', result.is_error ? 'Error' : call.name === 'delegate' ? 'Report' : 'Result'),
        h('pre' + (result.is_error ? '.err' : ''), result.content.length > 12000 ? result.content.slice(0, 12000) + '\n… (truncated in view)' : result.content));
    }
  }
  async undo(meta, btn) {
    try {
      let r = await api(`/api/checkpoints/${meta.checkpoint}/undo`, 'POST', {});
      if (r.conflict) {
        const { confirmDialog } = await import('../ui.js');
        if (!(await confirmDialog({ title: 'File changed since this edit', message: r.message, confirm: 'Undo anyway', danger: true }))) return;
        r = await api(`/api/checkpoints/${meta.checkpoint}/undo`, 'POST', { force: true });
      }
      if (r.ok) { meta.undone = true; btn.disabled = true; btn.lastChild.textContent = 'Undone'; toast(`Restored ${meta.path.split('/').pop()}`); this.view.ctx.changed && this.view.ctx.changed(); }
    } catch (e) { toastError(e); }
  }
  /** Nested subagent transcript. */
  updateSub(active) {
    const sub = this.call.sub || [];
    if (!this.subEl) {
      this.subEl = h('div.sub');
      this.subViews = new Map();
      put(this.subHolder, h('div.lbl', icon('account_tree', 's16'), 'Subagent activity'), this.subEl);
      if (!this.userToggled) this.setOpen(true);
    }
    const results = new Map(sub.filter((x) => x.role === 'tool').map((x) => [x.tool_call_id, x]));
    const ctx = { ...this.view.ctx, nested: true, results: () => results, isLast: () => false, regenerate: null, liveParent: active };
    for (const sm of sub) {
      if (sm.role !== 'assistant') continue;
      let v = this.subViews.get(sm);
      if (!v) { v = new AssistantView(sm, ctx); this.subViews.set(sm, v); put(this.subEl, v.root); } else { v.ctx = ctx; v.update(); }
    }
  }
}

/** Pictures (`[{url, prompt}]`) as figures that open full size in a new tab. Only same-origin or data URLs. */
export function pictures(list) {
  const safe = (u) => typeof u === 'string' && (u.startsWith('/') && !u.startsWith('//') || u.startsWith('data:image/'));
  return h('div.cx-pictures', list.filter((p) => p && safe(p.url)).map((p) => h('figure.cx-picture',
    h('a', { href: p.url, target: '_blank', rel: 'noopener', title: 'Open full size' }, h('img', { src: p.url, alt: p.prompt || 'Generated image', loading: 'lazy' })),
    p.prompt ? h('figcaption.body-s.muted', p.prompt) : null)));
}
const fileSize = (n) => (n == null ? '' : n < 1024 ? `${n} B` : n < 1048576 ? `${(n / 1024).toFixed(n < 10240 ? 1 : 0)} KB` : `${(n / 1048576).toFixed(1)} MB`);
/** A collapsed chip for an attached document; expands to the extracted text. */
export function fileChip(f) {
  const d = h('details.cx-file', h('summary', icon('description', 's16'), h('span.cx-file-name', f.name || 'file'),
    h('span.cx-file-size', [fileSize(f.size), f.chars != null ? `${f.chars.toLocaleString()} chars` : ''].filter(Boolean).join(' · '))));
  d.addEventListener('toggle', () => {
    if (d.open && !d.querySelector('pre')) { const t = String(f.text || ''); put(d, h('pre.plain', t.length > 20000 ? t.slice(0, 20000) + '\n… (shortened in view)' : t)); }
  });
  return d;
}

export function userBubble(m, { onEdit, onCopy, onBranch, extra } = {}) {
  const node = h('div.msg.user');
  const bubble = h('div.bubble');
  for (const src of m.images || []) put(bubble, h('img', { src, alt: 'attachment' }));
  if ((m.files || []).length) put(bubble, h('div.cx-files', m.files.map(fileChip)));
  if ((m.audio || []).length) put(bubble, audioPlayers(m.audio));   // audioin: voice messages / audio files
  const text = h('div.utext');
  // show @mentions as chips
  const parts = (m.content || '').split(/(@(?:~|\.{1,2})?\/?[\w.\-]+(?:\/[\w.\-]+)*)/g);
  for (const p of parts) put(text, /^@[\w.~/-]+$/.test(p) && /[./]/.test(p) ? h('span.mention', p) : p);
  put(bubble, text);
  put(node, h('div.uactions',
    onEdit ? h('button.icon-btn.small', { title: 'Edit and resend (keeps the original as a branch)', onclick: onEdit }, icon('edit')) : null,
    onBranch ? h('button.icon-btn.small.adv-only', { title: 'Branch from here', onclick: onBranch }, icon('account_tree')) : null,
    h('button.icon-btn.small', { title: 'Copy', onclick: onCopy }, icon('content_copy'))), bubble);
  if (extra) put(node, extra);
  return node;
}
export const noticeEl = (m) => h('div.msg.notice' + (m.error ? '.error' : ''), icon(m.error ? 'error' : 'info', 's18'), h('span', m.content));
export const summaryEl = (m) => {
  const d = h('details.msg.summary', h('summary', icon('compress', 's18'), 'Earlier conversation was compacted into a summary'), h('div.content', { html: md(m.content || '') }));
  return d;
};
