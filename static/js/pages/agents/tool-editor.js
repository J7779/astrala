// The custom tool dialog: name, code, parameter schema, approval and a test runner. Imported tools stay untrusted,
// and so switched off, until someone has read the code and said so here.

import { h, icon, S, api, duration, put } from '../../core.js';
import { toast, toastError, dialog, field, switchRow } from '../../ui.js';
import { mark } from './draft.js';

function codeArea(value, rows = 14) {
  const ta = h('textarea.input.mono.code-area', { rows, spellcheck: 'false', autocapitalize: 'off', autocomplete: 'off' });
  ta.value = value;
  ta.addEventListener('keydown', (e) => {
    if (e.key === 'Tab') { e.preventDefault(); const s = ta.selectionStart; ta.setRangeText('  ', s, ta.selectionEnd, 'end'); ta.dispatchEvent(new Event('input')); }
    if (e.key === 'Enter') { const line = ta.value.slice(0, ta.selectionStart).split('\n').pop(); const ind = /^\s*/.exec(line)[0] + (/[[({]\s*$/.test(line) ? '  ' : ''); if (ind) { e.preventDefault(); ta.setRangeText('\n' + ind, ta.selectionStart, ta.selectionEnd, 'end'); ta.dispatchEvent(new Event('input')); } }
  });
  return ta;
}
/** Edit tool `index` of the agent (null: a new one). The tool goes into the draft; saving the agent stores it. */
export function editTool(A, index, ctx) {
  const tpl = S.agentMeta.toolTemplate || { code: 'function run(args) {\n  return "ok";\n}\n', parameters: { type: 'object', properties: {} } };
  const isNew = index === null;
  const t = isNew ? { name: '', description: '', code: tpl.code, parameters: tpl.parameters, timeout: 30, needs_approval: true, enabled: true, trusted: true } : JSON.parse(JSON.stringify(A.custom_tools[index]));
  const name = h('input.mono', { type: 'text', value: t.name, placeholder: 'snake_case_name', spellcheck: 'false' });
  const desc = h('textarea', { rows: 2, placeholder: 'What the tool does and when the model should call it.' }); desc.value = t.description;
  const code = codeArea(t.code, 16);
  const schema = codeArea(JSON.stringify(t.parameters, null, 2), 10);
  const timeout = h('input', { type: 'number', min: 1, max: 600, value: t.timeout });
  const args = codeArea('{\n  \n}', 4);
  try { const props = Object.keys(t.parameters.properties || {}); if (props.length) args.value = JSON.stringify(Object.fromEntries(props.map((k) => [k, t.parameters.properties[k].type === 'integer' || t.parameters.properties[k].type === 'number' ? 1 : t.parameters.properties[k].type === 'boolean' ? true : 'example'])), null, 2); } catch {}
  const out = h('div.test-out');
  let approval = t.needs_approval; let trusted = t.trusted;
  const collect = () => {
    let params;
    try { params = JSON.parse(schema.value || '{}'); } catch (e) { throw new Error(`The parameter schema is not valid JSON: ${e.message}`); }
    return { ...t, name: name.value.trim(), description: desc.value, code: code.value, parameters: params, timeout: +timeout.value || 30, needs_approval: approval, trusted };
  };
  const test = async (btn) => {
    let tool;
    try { tool = collect(); } catch (e) { toastError(e); return; }
    btn.disabled = true; out.textContent = ''; put(out, h('div.row', h('span.spinner.small'), 'Running in a separate process…'));
    try {
      const r = await api('/api/tools/test', 'POST', { name: tool.name || 'test_tool', code: tool.code, parameters: tool.parameters, timeout: tool.timeout, args: args.value });
      out.textContent = '';
      put(out, h('div.row.gap8', h('span.chip.small.static.' + (r.ok ? 'ok' : 'err'), icon(r.ok ? 'check_circle' : 'error'), r.ok ? 'Returned' : r.timed_out ? 'Timed out' : 'Failed'), h('span.body-s.muted', duration(r.duration || 0))),
        h('pre' + (r.ok ? '' : '.err'), r.ok ? (typeof r.result === 'string' ? r.result : JSON.stringify(r.result, null, 2)) : `${r.error}${r.traceback ? '\n\n' + r.traceback : ''}`),
        r.stdout && r.stdout.trim() ? [h('div.lbl', 'Printed output'), h('pre', r.stdout)] : null);
    } catch (e) { out.textContent = ''; put(out, h('pre.err', e.message)); }
    btn.disabled = false;
  };
  const runBtn = h('button.btn.small.tonal', { onclick: () => test(runBtn) }, icon('play_arrow'), 'Run test');
  dialog({ title: isNew ? 'New custom tool' : `Custom tool · ${t.name}`, iconName: 'code', size: 'xwide',
    body: h('div.tool-editor',
      h('div.col',
        !trusted ? h('div.banner.warn', icon('gpp_maybe'), h('div.grow', h('b', 'This tool came from an imported agent.'), h('div.body-s', 'It will not run until you have read the code and trust it.')),
          h('button.btn.small.filled', { onclick: (e) => { trusted = true; t.enabled = true; e.currentTarget.closest('.banner').remove(); toast('Marked as trusted. Save to apply.'); } }, 'I have reviewed it')) : null,
        h('div.grid2', field('Name', name, 'The model calls the tool by this name.'), field('Timeout (seconds)', timeout)),
        field('Description', desc),
        field('JavaScript code', code, 'Define function run(args); args is one object matching the schema. Return a string or anything JSON can represent. console.log output is captured.')),
      h('div.col',
        field('Parameters (JSON schema)', schema),
        switchRow('Ask before each call', 'Recommended. In Ask mode you approve every call; turn off only for harmless tools.', approval, (v) => { approval = v; }),
        h('div.card.filled.col.gap8', h('div.row', h('div.title-s.grow', 'Test'), runBtn), field('Arguments (JSON)', args), out))),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: isNew ? 'Add tool' : 'Apply', kind: 'filled', run: (x) => {
      let tool;
      try { tool = collect(); } catch (e) { toastError(e); return; }
      if (!/^[A-Za-z_][A-Za-z0-9_]{0,47}$/.test(tool.name)) { toast('Name the tool with letters, digits and underscores, starting with a letter.', { error: true }); return; }
      if (A.custom_tools.some((o, i) => o.name === tool.name && i !== index)) { toast('Another tool already has that name.', { error: true }); return; }
      if (isNew) A.custom_tools.push(tool); else A.custom_tools[index] = tool;
      x.close(); mark(); ctx.redraw(); toast('Remember to save the agent.');
    } }] });
}
