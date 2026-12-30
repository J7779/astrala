// "New agent from a template": the gallery of ready-made agents.

import { h, icon, api, loadCss } from '../../core.js';
import { toast, toastError, dialog } from '../../ui.js';
import { API, chip } from './testing-common.js';

export async function openTemplateGallery() {
  loadCss('/static/css/studiotest.css');
  const { templates } = await api(`${API}/templates`);
  const d = dialog({ title: 'New agent from a template', iconName: 'auto_awesome', size: 'wide', body: h('div.st-gallery', templates.map((t) => h('div.st-tpl',
    h('div.st-row', h('span.avatar', { style: { background: t.color || 'var(--primary)' } }, icon(t.icon || 'smart_toy', 'fill')), h('div.grow', h('b', t.name), h('div.body-s.muted', t.category))),
    h('p.body-s', t.description), h('div.st-row', t.suggested_tools.length ? chip(`tools: ${t.suggested_tools.join(', ')}`, 'muted') : null, t.needs_knowledge ? chip('needs a knowledge base', 'muted') : null,
      t.guardrails ? chip('guardrails', 'muted') : null, t.cases ? chip(`${t.cases} tests`, 'muted') : null),
    h('div.st-row', h('span.grow'), h('button.btn.small.filled', { onclick: async () => {
      try { const r = await api(`${API}/templates/${t.id}/create`, 'POST', {}); d.close(); toast(`Created ${r.agent.name}`); for (const n of r.notes) toast(n); location.hash = `#/agents/${r.agent.id}`; } catch (e) { toastError(e); }
    } }, icon('add'), 'Use template'))))), actions: [{ label: 'Close' }] });
  return d;
}
