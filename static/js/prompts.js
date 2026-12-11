// Prompt library: saved prompts with {{variable}} and {{variable|default}} placeholders.
// openPromptLibrary({ onInsert }) shows a dialog to search, create, edit, delete and pick a prompt;
// a picked prompt with variables asks for their values first, then onInsert(text) receives the filled text.

import { h, icon, put, api, BOOT, debounce, downloadUrl, loadCss } from './core.js';
import { dialog, toast, toastError, confirmDialog, field, switchRow, emptyState } from './ui.js';

const VAR_RE = /\{\{\s*([A-Za-z_][\w .-]{0,47}?)\s*(?:\|([^{}]*?))?\s*\}\}/g;

/** The variables of a prompt in order of first appearance: [{ name, default }] (default is null when none). */
export function variablesOf(text) {
  const seen = new Map();
  for (const m of String(text ?? '').matchAll(VAR_RE)) {
    const name = m[1].trim();
    const def = m[2] !== undefined ? m[2].trim() : null;
    if (!seen.has(name)) seen.set(name, { name, default: def });
    else if (seen.get(name).default === null && def !== null) seen.get(name).default = def;
  }
  return [...seen.values()];
}

/** Replace each placeholder with values[name]; an empty or missing value falls back to the default (or ''). */
export function fillVariables(text, values = {}) {
  return String(text ?? '').replace(VAR_RE, (_, name, def) => {
    const v = values[name.trim()];
    return v !== undefined && v !== null && String(v) !== '' ? String(v) : (def ?? '').trim();
  });
}

const canShareRole = () => !!(BOOT.me && (BOOT.me.is_admin || BOOT.me.is_builder)) && BOOT.config && BOOT.config.mode === 'server';

export function openPromptLibrary({ onInsert } = {}) {
  loadCss('/static/css/chatx.css');
  let prompts = []; let q = '';
  const list = h('div.cx-prompt-list', { role: 'list' });
  const search = h('input', { type: 'search', placeholder: 'Search prompts', 'aria-label': 'Search prompts', oninput: debounce((e) => { q = e.target.value.trim(); load(); }, 200) });
  const fileIn = h('input', { type: 'file', accept: 'application/json,.json', hidden: true, onchange: importFile });
  const d = dialog({
    title: 'Prompt library', iconName: 'library_books', size: 'wide', className: 'cx-prompts',
    body: h('div.cx-prompts-body',
      h('div.cx-prompts-bar', h('div.search.grow', icon('search'), search),
        h('button.btn.tonal', { type: 'button', onclick: () => edit(null) }, icon('add'), 'New')),
      list, fileIn),
    actions: [
      { label: 'Import', icon: 'upload', run: () => fileIn.click() },
      { label: 'Export', icon: 'download', run: () => downloadUrl('/api/prompts/export') },
      'spacer', { label: 'Close', kind: 'text' }],
  });

  async function load() {
    try { prompts = (await api('/api/prompts' + (q ? `?q=${encodeURIComponent(q)}` : ''))).prompts; } catch (e) { toastError(e); return; }
    render();
  }
  function render() {
    list.textContent = '';
    if (!prompts.length) {
      put(list, emptyState('library_books', q ? 'No matching prompts' : 'No prompts yet', q ? '' : 'Save prompts you use often. Write {{name}} or {{name|default}} for parts you fill in each time.'));
      return;
    }
    for (const p of prompts) {
      const vars = variablesOf(p.text);
      put(list, h('div.cx-prompt', { role: 'listitem' },
        h('button.cx-prompt-main', { type: 'button', title: 'Use this prompt', onclick: () => pick(p) },
          h('div.cx-prompt-title', p.title, p.shared ? h('span.chip.small.static', icon('public'), 'Shared') : null),
          h('div.cx-prompt-text', p.text.slice(0, 240)),
          (p.tags.length || vars.length) ? h('div.cx-prompt-tags', p.tags.map((t) => h('span.chip.small.static', t)),
            vars.length ? h('span.chip.small.static', icon('tune'), `${vars.length} variable${vars.length === 1 ? '' : 's'}`) : null) : null),
        p.mine ? h('div.cx-prompt-actions',
          h('button.icon-btn', { type: 'button', title: 'Edit', 'aria-label': `Edit ${p.title}`, onclick: () => edit(p) }, icon('edit')),
          h('button.icon-btn', { type: 'button', title: 'Delete', 'aria-label': `Delete ${p.title}`, onclick: () => remove(p) }, icon('delete'))) : null));
    }
  }
  async function remove(p) {
    if (!(await confirmDialog({ title: 'Delete prompt?', message: `“${p.title}” will be removed.`, confirm: 'Delete', danger: true }))) return;
    try { await api(`/api/prompts/${p.id}`, 'DELETE'); load(); } catch (e) { toastError(e); }
  }
  function edit(p) {
    const title = h('input', { value: p ? p.title : '', maxlength: 200, 'aria-label': 'Title' });
    const text = h('textarea', { rows: 8, 'aria-label': 'Prompt text', placeholder: 'Summarise {{text}} in {{words|100}} words.' }, p ? p.text : '');
    const tags = h('input', { value: p ? p.tags.join(', ') : '', placeholder: 'writing, code', 'aria-label': 'Tags' });
    let shared = p ? p.shared : false;
    const ed = dialog({
      title: p ? 'Edit prompt' : 'New prompt', iconName: 'edit_note', className: 'cx-prompt-edit',
      body: h('div.cx-form', field('Title', title), field('Prompt', text, 'Use {{name}} or {{name|default}} for parts to fill in when you use it.'),
        field('Tags', tags, 'Separated by commas.'),
        canShareRole() ? switchRow('Share with everyone', 'Every account on this server can see and use it.', shared, (v) => { shared = v; }) : null),
      actions: ['spacer', { label: 'Cancel' }, { label: 'Save', kind: 'filled', run: async () => {
        const body = { title: title.value, text: text.value, tags: tags.value.split(',').map((t) => t.trim()).filter(Boolean) };
        if (canShareRole()) body.shared = shared;
        try { await api(p ? `/api/prompts/${p.id}` : '/api/prompts', p ? 'PUT' : 'POST', body); ed.close(); load(); } catch (e) { toastError(e); }
      } }],
    });
  }
  function pick(p) {
    const vars = variablesOf(p.text);
    const done = (text) => { d.close(); if (onInsert) onInsert(text); };
    if (!vars.length) { done(p.text); return; }
    const inputs = vars.map((v) => h('input', { 'aria-label': v.name, placeholder: v.default ?? '', value: '', 'data-var': v.name }));
    const fill = dialog({
      title: p.title, iconName: 'tune', className: 'cx-prompt-fill',
      body: h('form.cx-form', { onsubmit: (e) => { e.preventDefault(); insert(); } }, vars.map((v, i) => field(v.name, inputs[i], v.default ? `Default: ${v.default}` : null)), h('button', { type: 'submit', hidden: true })),
      actions: ['spacer', { label: 'Cancel' }, { label: 'Insert', kind: 'filled', run: () => insert() }],
    });
    function insert() {
      const values = Object.fromEntries(inputs.map((el) => [el.dataset.var, el.value]));
      fill.close();
      done(fillVariables(p.text, values));
    }
  }
  async function importFile() {
    const f = fileIn.files[0]; fileIn.value = '';
    if (!f) return;
    try {
      const r = await fetch('/api/prompts/import', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: await f.text() });
      const j = await r.json();
      if (!r.ok) throw new Error(j.detail || j.error || r.statusText);
      toast(`Imported ${j.imported} prompt${j.imported === 1 ? '' : 's'}` + (j.skipped ? ` (${j.skipped} skipped)` : ''));
      load();
    } catch (e) { toastError(e); }
  }
  load();
  return d;
}
