// Shared by the parts of the Knowledge+ tab (knowledgex.js). `st` is the tab's state:
//   { A, ctx, el, kbId, info, refresh() }   info: GET /api/kbx/<kb>/info; refresh(): ask again and redraw the sources.

export const short = (s, n = 160) => (s && s.length > n ? s.slice(0, n) + '…' : s || '');
export const kbOf = (st) => st.A.knowledge.find((k) => k.id === st.kbId);
export const q = (st) => `agent_id=${encodeURIComponent(st.A.id)}`;

/** The retrieval settings of a knowledge base, as test searches send them (also before they are saved). */
export const pick = (kb) => ({ rerank: kb.rerank, rerank_model: kb.rerank_model, rewrite: kb.rewrite, multi_query: kb.multi_query, rewrite_model: kb.rewrite_model, parent_tokens: kb.parent_tokens, ann: kb.ann });

/** The retrieval settings that differ from the defaults, in words. */
export function customSettings(kb) {
  const out = [];
  if (kb.rerank && kb.rerank !== 'off') out.push(kb.rerank === 'model' ? `results reordered by ${kb.rerank_model || 'a model'}` : 'results reordered');
  if (kb.rewrite) out.push('follow-up questions rewritten');
  if (kb.multi_query) out.push(`${kb.multi_query} extra phrasing${kb.multi_query > 1 ? 's' : ''} per question`);
  if ((kb.rewrite || kb.multi_query) && kb.rewrite_model) out.push(`rewriting with ${kb.rewrite_model}`);
  if (kb.parent_tokens) out.push(`surrounding text up to ${kb.parent_tokens} tokens`);
  if (kb.ann && kb.ann !== 'auto') out.push(kb.ann === 'exact' ? 'always exact search' : 'approximate search');
  return out;
}

/** Save the agent first when it has unsaved changes. Saving replaces the agent object, so the tab is reloaded after the
 *  action that needed it (st.stale). False: it could not be saved. */
export async function ensureSaved(st) {
  if (!st.ctx.isDirty()) return true;
  if (!(await st.ctx.save(true))) return false;
  st.stale = true;
  return true;
}
