// Agent Studio → Test: the tab with test suites (test-suites.js), guardrails (guardrails.js), environments and solutions
// (environments.js) and insights (feedback.js). The docked "Test your agent" panel is test-panel.js, the template
// gallery templates.js; both are re-exported here because other pages import them from this module.

import { h, icon, put, loadCss } from '../../core.js';
import { tabs } from '../../ui.js';
import { suites } from './test-suites.js';
import { guard } from './guardrails.js';
import { environments } from './environments.js';
import { insights } from './feedback.js';
import { openTemplateGallery } from './templates.js';

export { mountTestPanel } from './test-panel.js';
export { importSolution } from './environments.js';
export { openTemplateGallery };

let sub = 'suites';

export const tab = {
  id: 'testing', label: 'Test', icon: 'science',
  render(el, A, ctx) {
    loadCss('/static/css/studiotest.css');
    const body = h('div.st-body');
    const bar = tabs([{ id: 'suites', label: 'Suites', icon: 'checklist' },
      { id: 'guard', label: 'Guardrails', icon: 'shield' }, { id: 'env', label: 'Environments', icon: 'deployed_code' },
      { id: 'insights', label: 'Insights', icon: 'insights' }], sub, (id) => { sub = id; draw(); });
    const draw = () => {
      body.textContent = '';
      const fn = { suites, guard, env: environments, insights }[sub] || suites;
      Promise.resolve(fn(body, A, ctx)).catch((e) => { put(body, h('div.banner.warn', icon('error'), e.message || String(e))); });
    };
    put(el, h('div.st', h('div.st-head', h('p.body-m.muted.grow', 'Keep tests that catch regressions before you publish. To chat with the agent and see what it does, use the “Test your agent” panel.'),
      ctx.openPanel ? h('button.btn.small.tonal', { onclick: () => ctx.openPanel() }, icon('forum'), 'Test your agent') : null,
      h('button.btn.small.text', { onclick: openTemplateGallery }, icon('auto_awesome'), 'New agent from a template')), bar, body));
    draw();
  },
};
