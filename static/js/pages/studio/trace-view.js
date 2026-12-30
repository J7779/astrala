// The step trace of one test reply (Advanced mode, List view of the activity map): topic and flow, tools with their
// arguments and results, knowledge, guardrails, the exact system prompt and timings.

import { h, icon, num } from '../../core.js';
import { field } from '../../ui.js';
import { pre, chip, fmtS } from './testing-common.js';

export function traceView(t) {
  const sec = (title, ic, content, open = false) => h('details.st-sec', { open }, h('summary', icon(ic), title), content);
  const tools = t.tools || [];
  const g = t.guardrails || [];
  const chunks = (t.knowledge || {}).chunks || [];
  return h('div.st-trace',
    h('div.st-chips', chip(t.model || 'model ?'), chip(`${num((t.tokens || {}).prompt)} in · ${num((t.tokens || {}).output)} out`), chip(fmtS((t.timing || {}).total)),
      t.topic ? chip(`topic: ${t.topic.name}`, 'ok') : null, tools.length ? chip(`${tools.length} tool call${tools.length > 1 ? 's' : ''}`) : null,
      chunks.length ? chip(`${chunks.length} excerpts`) : null, g.length ? chip(`${g.length} guardrail event${g.length > 1 ? 's' : ''}`, 'warn') : null,
      chip(t.test_session ? 'test session' : 'counted in analytics', 'muted'), t.target ? chip(t.target, 'muted') : null),
    sec('Topic and flow', 'account_tree', h('div', t.topic ? h('p', h('b', t.topic.name), ` (${t.topic.kind}) — ${t.topic.why}`) : h('p.muted', 'No topic fired; the model answered with the agent instructions.'),
      (t.flows || []).length ? pre(t.flows) : h('p.muted', 'No flow events (shown here when a flows package emits them).'),
      t.variables ? field('Variables', pre(t.variables)) : null)),
    sec(`Tools (${tools.length})`, 'build', tools.length ? h('div.st-list', tools.map((c) => h('div.st-tool', h('div.st-row', h('b', c.name), chip(c.approval, c.approval === 'denied' || c.approval === 'refused' ? 'bad' : ''), c.is_error ? chip('error', 'bad') : null, h('span.grow'), h('span.muted', fmtS(c.duration))),
      field('Arguments', pre(c.arguments || {})), field('Result', pre(c.result || ''))))) : h('p.muted', 'No tool calls.'), tools.length > 0),
    sec(`Knowledge (${chunks.length})`, 'menu_book', chunks.length ? h('div.st-list', (t.knowledge.queries || []).map((q) => h('p', 'Query: ', h('i', q))),
      chunks.map((c) => h('div.st-chunk', h('div.st-row', h('b', `[${c.n}] ${c.title || ''}`), c.locator ? h('span.muted', c.locator) : null, h('span.grow'), chip(`score ${c.score != null ? Number(c.score).toFixed(3) : '–'}`)), h('div.body-s', c.snippet || '')))) : h('p.muted', 'No knowledge was retrieved.')),
    g.length ? sec(`Guardrails (${g.length})`, 'shield', h('div.st-list', g.map((e) => h('div.st-row', chip(e.action, e.action === 'block' ? 'bad' : 'warn'), h('b', e.kind), h('span.muted', `${e.stage || ''} · ${e.rule || ''}`), h('span.body-s', e.detail || '')))), true) : null,
    sec('System prompt', 'description', t.system_prompt ? pre(t.system_prompt) : h('p.muted', 'Not captured (the reply did not reach the model).')),
    sec('Timing', 'timer', h('div', h('p', `Total ${fmtS((t.timing || {}).total)} · first text after ${fmtS((t.timing || {}).first_text)}`),
      (t.timing || {}).steps?.length ? pre(t.timing.steps) : null, (t.notices || []).length ? field('Notices', pre(t.notices.join('\n'))) : null)));
}
