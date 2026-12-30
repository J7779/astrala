// Starters tab: example prompts on the agent's empty chat screen.

import { h, icon, put } from '../../core.js';
import { mark } from './draft.js';

export const tab = {
  id: 'starters', label: 'Starters', icon: 'lightbulb', count: (A) => A.starters.length || null, shown: (A) => A.starters.length > 0,
  render(A) {
    // Rows are edited here and written back whole: the server drops empty ones, so a row's place in the agent can move.
    const rows = [...A.starters];
    const write = () => { A.starters = rows.filter((s) => s.trim()); mark(); };
    const box = h('div.col.gap8');
    const draw = () => {
      box.textContent = '';
      put(box, h('p.body-m.muted', 'Starter prompts appear on the agent’s empty chat screen. Up to eight.'));
      rows.forEach((s, i) => put(box, h('div.row.gap8', h('input.input.grow', { type: 'text', value: s, 'aria-label': `Starter ${i + 1}`, oninput: (e) => { rows[i] = e.target.value; write(); } }),
        h('button.icon-btn', { title: 'Remove', 'aria-label': `Remove starter ${i + 1}`, onclick: () => { rows.splice(i, 1); write(); draw(); } }, icon('close')))));
      if (rows.length < 8) put(box, h('div', h('button.btn.tonal', { onclick: () => { rows.push(''); draw(); box.querySelectorAll('input')[rows.length - 1].focus(); } }, icon('add'), 'Add starter')));
    };
    draw();
    return box;
  },
};
