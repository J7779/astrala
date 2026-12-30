// Agent Studio → Test → Insights: thumbs up / down and the questions the agent could not answer.

import { h, icon, api, put, ago } from '../../core.js';
import { toast, toastError } from '../../ui.js';
import { API, chip, card } from './testing-common.js';

export async function insights(root, A) {
  const r = await api(`${API}/agents/${A.id}/insights`);
  const toCase = async (q) => { try { await api(`${API}/agents/${A.id}/gaps/to-case`, 'POST', { question: q }); toast('Added to the “Unanswered questions” suite'); } catch (e) { toastError(e); } };
  const reasons = { fallback: 'fallback', low_confidence: 'low confidence', guardrail_refusal: 'guardrail refusal' };
  put(root, h('div.st-grid',
    h('div.st-envs', card('Thumbs up', 'arrow_upward', h('b.st-big', String(r.up))), card('Thumbs down', 'arrow_downward', h('b.st-big', String(r.down)))),
    card('Feedback', 'star', r.feedback.length ? h('div.st-list', r.feedback.slice(0, 100).map((f) => h('div.st-item', h('div.st-row', icon(f.rating === 'up' ? 'arrow_upward' : 'arrow_downward', f.rating === 'up' ? 'ok' : 'bad'), h('span', f.rating === 'up' ? 'Good' : 'Bad'), h('span.muted', ago(f.ts)), h('span.grow'),
      f.question ? h('button.btn.small.text', { onclick: () => toCase(f.question) }, icon('task_alt'), 'Test case') : null),
    f.question ? h('div', h('b', 'Q: '), f.question) : null, f.reply ? h('div.body-s.muted', f.reply) : null, f.comment ? h('div.body-s', '“', f.comment, '”') : null))) : h('p.muted', 'No ratings yet (people rate replies on the published page and widget).')),
    card(`Unanswered questions (${r.gaps.length})`, 'help', r.gaps.length ? h('div.st-list', r.gaps.slice(0, 100).map((g) => h('div.st-item', h('div.st-row', chip(reasons[g.reason] || g.reason, g.reason === 'guardrail_refusal' ? 'warn' : 'bad'), h('span.muted', g.ts ? ago(g.ts) : ''), h('span.grow'),
      h('button.btn.small.text', { onclick: () => toCase(g.question) }, icon('task_alt'), 'Test case')), h('div', g.question), g.reply ? h('div.body-s.muted', g.reply) : null))) : h('p.muted', 'Nothing found in the stored conversations.'))));
}
