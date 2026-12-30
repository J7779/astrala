// Settings → MCP servers: remote servers (URL), their state, and a form to add one. Local (stdio) servers are in mcpx.js.

import { h, icon, S, api, put } from '../core.js';
import { toastError, confirmDialog, field, switchEl } from '../ui.js';

let timer = 0;

function serverRow(s, refresh) {
  const detail = s.status === 'connected' ? `${s.tools.length} tool${s.tools.length === 1 ? '' : 's'} · ${s.transport === 'sse' ? 'SSE' : 'Streamable HTTP'}` : s.status === 'error' ? s.error : s.status;
  return h('div.card.outlined.row', h('span.dot.' + s.status),
    h('div.grow', h('div.title-s', s.name), h('div.body-s.muted.mono.ellipsis', s.url), h('div.body-s' + (s.status === 'error' ? '' : '.muted'), { style: s.status === 'error' ? { color: 'var(--error)' } : {} }, detail)),
    switchEl(s.enabled, async (v) => { await api(`/api/mcp/${s.name}/enabled`, 'POST', { enabled: v }); refresh(); }, { label: `Enable ${s.name}` }),
    h('button.icon-btn', { title: 'Reconnect', 'aria-label': `Reconnect ${s.name}`, onclick: async () => { await api(`/api/mcp/${s.name}/reconnect`, 'POST', {}); refresh(); } }, icon('sync')),
    h('button.icon-btn', { title: 'Remove', 'aria-label': `Remove ${s.name}`, onclick: async () => { if (await confirmDialog({ title: `Remove ${s.name}?`, confirm: 'Remove', danger: true })) { await api(`/api/mcp/${s.name}`, 'DELETE'); refresh(); } } }, icon('delete')));
}

export const section = {
  id: 'mcp', label: 'MCP servers', icon: 'extension', onMode() {},   // the same in both modes
  render() {
    const list = h('div.col.gap8');
    const refresh = async () => {
      clearTimeout(timer);
      let servers;
      try { servers = (await api('/api/mcp')).servers; S.tools = (await api('/api/tools')).tools; } catch { return; }
      if (!list.isConnected) return;
      list.textContent = '';
      if (!servers.length) put(list, h('div.body-m.muted', 'No MCP servers yet.'));
      put(list, servers.map((s) => serverRow(s, refresh)));
      if (servers.some((s) => s.status === 'connecting')) timer = setTimeout(() => { if (list.isConnected) refresh(); }, 1000);
    };
    const url = h('input', { type: 'url', placeholder: 'https://example.com/mcp', spellcheck: 'false' });
    const name = h('input', { type: 'text', placeholder: 'Optional' });
    const token = h('input', { type: 'password', placeholder: 'Optional', autocomplete: 'off' });
    refresh();
    return h('div.col.gap16', list,
      h('div.card.outlined.col', h('div.title-s', 'Add a server'), field('Server URL', url), h('div.grid2', field('Name', name), field('Bearer token', token)),
        h('div.row', h('span.body-s.muted.grow', 'Streamable HTTP is tried first, then SSE. MCP tools always ask before running unless the chat is in Auto mode.'),
          h('button.btn.filled', { onclick: async () => { try { await api('/api/mcp', 'POST', { url: url.value, name: name.value, token: token.value }); url.value = name.value = token.value = ''; refresh(); } catch (e) { toastError(e); } } }, icon('add'), 'Add server'))));
  },
};
