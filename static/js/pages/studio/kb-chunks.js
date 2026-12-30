// Knowledge+ → chunks: the viewer / editor of a source's chunks, and the dialog a citation opens
// (#/agents/<agent>/knowledgex/<kb>/<chunk>).

import { h, icon, api, put, num } from '../../core.js';
import { toast, toastError, dialog } from '../../ui.js';
import { short, q } from './kb-common.js';

export async function chunksDialog(st, s) {
  const list = h('div.col.gap8.kbx-chunks');
  const search = h('input.input', { type: 'search', placeholder: 'Find in chunks', 'aria-label': 'Find in chunks' });
  let offset = 0;
  const pager = h('div.row.gap8');
  const load = async () => {
    const r = await api(`/api/kbx/${st.kbId}/sources/${s.id}/chunks?${q(st)}&offset=${offset}&limit=25&q=${encodeURIComponent(search.value)}`);
    list.textContent = '';
    if (!r.chunks.length) put(list, h('div.body-m.muted', 'No chunks.'));
    for (const c of r.chunks) put(list, chunkEditor(st, c, load));
    pager.textContent = '';
    put(pager, h('span.body-s.muted.grow', `${offset + 1}–${Math.min(offset + 25, r.total)} of ${num(r.total)}`),
      h('button.btn.text', { disabled: offset === 0, onclick: () => { offset = Math.max(0, offset - 25); load(); } }, 'Previous'),
      h('button.btn.text', { disabled: offset + 25 >= r.total, onclick: () => { offset += 25; load(); } }, 'Next'));
  };
  search.addEventListener('change', () => { offset = 0; load(); });
  dialog({ title: `Chunks · ${s.title}`, iconName: 'article', size: 'large', body: h('div.col.gap12', search, list, pager), actions: [{ label: 'Close' }] });
  load().catch(toastError);
}

function chunkEditor(st, c, reload) {
  const ta = h('textarea.input.kbx-chunk-text', { rows: Math.min(10, Math.max(3, Math.ceil(c.text.length / 90))), 'aria-label': `Text of chunk ${c.id}` }, c.text);
  ta.value = c.text;
  const meta = [c.doc && c.doc !== c.title ? c.doc : null, c.locator, c.page ? `page ${c.page}` : null, c.start != null ? `chars ${c.start}–${c.end}` : null].filter(Boolean).join(' · ');
  const save = async (patch) => { try { const r = await api(`/api/kbx/${st.kbId}/chunks/${c.id}`, 'PATCH', { agent_id: st.A.id, ...patch }); toast(patch.text != null ? (r.reembedded ? 'Saved and re-embedded' : 'Saved') : (patch.disabled ? 'Chunk disabled' : 'Chunk enabled')); reload(); } catch (e) { toastError(e); } };
  return h('div.kbx-chunk' + (c.disabled ? '.off' : ''), { id: `kbx-chunk-${c.id}` },
    h('div.row.gap8.wrap', h('span.chip.small.static.mono', `#${c.ord + 1}`), h('span.body-s.muted.grow.ellipsis', meta || c.title),
      c.edited ? h('span.chip.small.static.tonal', 'edited') : null, c.disabled ? h('span.chip.small.static.warn', 'disabled') : null,
      c.has_vec ? null : h('span.chip.small.static', { title: 'No vector: keyword search only' }, 'no vector'),
      c.url ? h('a.btn.text', { href: c.url, target: '_blank', rel: 'noopener noreferrer' }, icon('open_in_new'), 'Page') : null),
    ta,
    h('div.row.gap8', h('button.btn.tonal', { onclick: () => save({ text: ta.value }) }, icon('save'), 'Save & re-embed'),
      h('button.btn.text', { onclick: () => save({ disabled: !c.disabled }) }, icon(c.disabled ? 'visibility' : 'visibility_off'), c.disabled ? 'Enable' : 'Disable')));
}

export async function chunkDialog(st, chunkId) {
  try {
    const r = await api(`/api/kbx/${st.kbId}/chunks/${chunkId}?${q(st)}`);
    const c = r.chunk;
    const where = [r.source.title, c.doc && c.doc !== r.source.title ? c.doc : null, c.locator, c.page ? `page ${c.page}` : null, c.start != null ? `characters ${c.start}–${c.end}` : null].filter(Boolean).join(' · ');
    dialog({ title: 'Source excerpt', iconName: 'article', size: 'large', body: h('div.col.gap8',
      h('div.body-s.muted', where), c.url ? h('a', { href: c.url, target: '_blank', rel: 'noopener noreferrer' }, c.url) : null,
      r.before ? h('div.kbx-ctx', short(r.before.text, 600)) : null,
      h('mark.kbx-cited', c.text),
      r.after ? h('div.kbx-ctx', short(r.after.text, 600)) : null,
      h('button.btn.text', { onclick: () => chunksDialog(st, r.source) }, icon('article'), 'All chunks of this source')),
    actions: [{ label: 'Close' }] });
  } catch (e) { toastError(e); }
}
