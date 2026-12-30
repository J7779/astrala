// Analytics → Admin (server mode): usage and quotas per account, keys, top agents and errors.

import { h, num, compact, shortModel, api } from '../../core.js';
import { card, sortTable, iq } from './shared.js';

export async function build() {
  const d = await api('/api/insights/admin/usage?' + iq());
  const q = iq();
  const csv = (table) => `/api/insights/admin/usage?format=csv&table=${table}&${q}`;
  const pct = (v) => (v == null ? '–' : `${(v * 100).toFixed(v < 0.1 ? 1 : 0)}%`);
  const base = [{ key: 'replies', label: 'Requests', num: true, fmt: num }, { key: 'prompt_tokens', label: 'Prompt', num: true, fmt: compact }, { key: 'output_tokens', label: 'Output', num: true, fmt: compact }];
  return h('div.col.gap16',
    h('div.kpi-grid', h('div.card.filled.kpi', h('span.label-m.muted', 'Reply error rate'), h('div.kpi-v', pct(d.error_rates.replies))), h('div.card.filled.kpi', h('span.label-m.muted', 'Tool failure rate'), h('div.kpi-v', pct(d.error_rates.tools)))),
    h('div.chart-grid',
      card('Usage per account', 'Everyone on this server', sortTable([{ key: 'label', label: 'Account' }, ...base, { key: 'error_rate', label: 'Errors', num: true, fmt: pct }], d.per_user, { csv: csv('per_user') }), 'span2'),
      card('Quota consumption', 'Tokens in the last 24 hours against each account’s daily quota', sortTable([{ key: 'label', label: 'Account' }, { key: 'role', label: 'Role' },
        { key: 'used_24h', label: 'Used', num: true, fmt: compact }, { key: 'quota', label: 'Quota', num: true, fmt: (v) => (v ? compact(v) : 'none') },
        { key: 'share', label: 'Share', num: true, fmt: (v) => (v == null ? '–' : h('span.quota', h('span.quota-bar', h('i', { style: { width: `${Math.min(100, v * 100)}%`, background: v >= 0.9 ? 'var(--error)' : 'var(--chart-1)' } })), pct(v))) }], d.quotas, { csv: csv('quotas') }), 'span2'),
      card('Per personal API key', 'OpenAI / Ollama-compatible API traffic', sortTable([{ key: 'label', label: 'Key' }, { key: 'owner', label: 'Owner' }, ...base, { key: 'error_rate', label: 'Errors', num: true, fmt: pct }], d.per_api_key, { csv: csv('per_api_key') })),
      card('Per published-agent key', 'Conversations through published agents', sortTable([{ key: 'label', label: 'Key' }, ...base], d.per_published_key, { csv: csv('per_published_key') })),
      card('Top agents', 'By total tokens', sortTable([{ key: 'label', label: 'Agent' }, ...base], d.top_agents, { csv: csv('top_agents') })),
      card('Errors by model', 'Replies that ended in an error', sortTable([{ key: 'key', label: 'Model', fmt: (v) => shortModel(v || 'unknown') }, { key: 'replies', label: 'Replies', num: true, fmt: num }, { key: 'errors', label: 'Errors', num: true, fmt: num }, { key: 'error_rate', label: 'Rate', num: true, fmt: pct }], d.errors_by_model, { csv: csv('errors_by_model') }))));
}
