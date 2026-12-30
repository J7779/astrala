// Agent Studio → Test → Environments: which version each environment serves (promote, roll back, variables), and
// solutions (an agent with its tests, guardrails and settings in one file).

import { h, icon, api, put, ago, downloadUrl } from '../../core.js';
import { toast, toastError, dialog, select, field, switchRow, segmented } from '../../ui.js';
import { API, lines, card, pickJson } from './testing-common.js';

export async function environments(root, A) {
  const st = await api(`${API}/agents/${A.id}/environments`);
  const versions = st.versions.map((v) => ({ value: String(v.version), label: `Version ${v.version}${v.note ? ` · ${v.note}` : ''}` }));
  const redraw = () => { root.textContent = ''; environments(root, A); };
  const envCard = (e) => {
    const pick = select([{ value: '', label: 'Choose a version' }, ...versions], '', null, 'input'); pick.setAttribute('aria-label', `Version for ${e.env}`);
    const vars = h('textarea', { rows: 3, value: Object.entries(e.vars || {}).map(([k, v]) => `${k}=${v}`).join('\n'), 'aria-label': `${e.env} variables` });
    return card(e.env[0].toUpperCase() + e.env.slice(1), e.env === 'production' ? 'public' : e.env === 'test' ? 'science' : 'build',
      h('p', e.version != null ? h('b', `Version ${e.version}`) : h('span.muted', 'No version yet'), e.env === 'production' && st.live_version != null ? h('span.muted', ` · published live: version ${st.live_version}`) : null),
      versions.length ? h('div.st-row', pick, h('button.btn.small.tonal', { onclick: async () => { if (!pick.value) return; try { await api(`${API}/agents/${A.id}/environments/${e.env}/promote`, 'POST', { version: Number(pick.value) }); toast(`Version ${pick.value} → ${e.env}`); redraw(); } catch (x) { toastError(x); } } }, icon('arrow_upward'), 'Promote'),
        h('button.btn.small.text', { onclick: async () => { try { await api(`${API}/agents/${A.id}/environments/${e.env}/rollback`, 'POST', {}); toast('Rolled back'); redraw(); } catch (x) { toastError(x); } } }, icon('undo'), 'Roll back')) : h('p.body-s.muted', 'Publish the agent to create versions.'),
      field('Variables (NAME=value; use {{env.NAME}} in instructions; secrets go in the vault as {{secret:NAME}})', vars),
      h('div.st-row', h('span.grow'), h('button.btn.small.text', { onclick: async () => {
        const obj = {}; for (const l of lines(vars.value)) { const i = l.indexOf('='); if (i > 0) obj[l.slice(0, i).trim()] = l.slice(i + 1).trim(); }
        try { await api(`${API}/agents/${A.id}/environments/${e.env}/vars`, 'PUT', { vars: obj }); toast('Variables saved'); } catch (x) { toastError(x); }
      } }, icon('save'), 'Save variables')));
  };
  const files = { v: false };
  put(root, h('div.st-grid', h('p.body-m.muted', 'Production is what the published agent serves: promoting to production makes that version live.'),
    h('div.st-envs', st.environments.map(envCard)),
    st.history.length ? card('History', 'history', h('div.st-list', st.history.map((x) => h('div.st-row.body-s', h('span.muted', ago(x.ts)), h('b', x.env), `${x.action}: ${x.previous ?? '–'} → ${x.version}`)))) : null,
    card('Solution', 'inventory_2', h('p.body-m', 'One file with the agent, its topics, tools, action definitions (no secrets), knowledge settings, guardrails, test suites and variables.'),
      switchRow('Include knowledge files (pasted text and uploads)', '', false, (v) => { files.v = v; }),
      h('div.st-row', h('button.btn.small.tonal', { onclick: () => downloadUrl(`${API}/agents/${A.id}/solution${files.v ? '?files=true' : ''}`) }, icon('file_download'), 'Export solution'),
        h('button.btn.small.text', { onclick: () => importSolution(A) }, icon('file_upload'), 'Import solution…')))));
}

export function importSolution(A) {
  pickJson(async (solution) => {
    const p = await api(`${API}/solutions/preview`, 'POST', { solution });
    const mode = segmented([{ value: 'new', label: 'Create a new agent' }, ...(A ? [{ value: 'replace', label: `Replace ${A.name}` }] : []), ...p.conflicts.filter((c) => !A || c.id !== A.id).map((c) => ({ value: `replace:${c.id}`, label: `Replace ${c.name}` }))], 'new');
    const k = p.counts;
    dialog({ title: `Import ${p.name}`, iconName: 'inventory_2', body: h('div.col',
      h('ul.body-m', h('li', `${k.topics} topics, ${k.knowledge} knowledge bases, ${k.files} files`), h('li', `${k.suites} test suites (${k.cases} cases)`), h('li', `Guardrails ${k.guardrails ? 'on' : 'off'}`),
        k.custom_tools.length ? h('li', `Custom tools: ${k.custom_tools.join(', ')}`) : null, Object.keys(k.env_vars).length ? h('li', `Variables: ${Object.entries(k.env_vars).map(([e, v]) => `${e} (${v.join(', ')})`).join('; ')}`) : null),
      p.conflicts.length ? h('div.banner.warn', icon('warning'), `You already have an agent named ${p.name}.`) : null,
      p.notes.map((n) => h('div.banner', icon('info'), n)), field('How', mode)),
    actions: [{ label: 'Cancel' }, { label: 'Import', kind: 'filled', run: async (d) => {
      try {
        const v = mode.value;
        const target = v === 'replace' ? A.id : v.startsWith('replace:') ? v.slice(8) : null;
        const r = await api(`${API}/solutions/import`, 'POST', { solution, on_conflict: target ? 'replace' : 'new', target_id: target });
        d.close(); toast(`Imported ${r.agent.name}`); for (const n of r.notes) toast(n);
        location.hash = `#/agents/${r.agent.id}`;
      } catch (e) { toastError(e); }
    } }] });
  });
}
