// Settings → Agents on your network: a second listener that serves published agents (hosted page, widget,
// web-key API) to other devices on the LAN, and nothing else of the app. Local mode only.
// Backend: astrala/features/lanserve.py (GET/PUT /api/lanserve), astrala/lanserve.py (the gate).

import { h, icon, api, BOOT, put, loadCss, copyText } from '../core.js';
import { toast, toastError, field, switchRow, select } from '../ui.js';

let box = null;

export const section = {
  id: 'lanserve', label: 'Agents on your network', icon: 'hub',
  visible: () => !(BOOT.config && BOOT.config.mode === 'server'),
  onMode() {},   // the same in both modes; what was typed stays
  render() {
    loadCss('/static/css/lanserve.css');
    box = h('div.col.gap16.lan-settings', h('div.muted', 'Loading…'));
    refresh();
    return box;
  },
};

async function refresh() {
  const el = box;
  let st;
  try { st = await api('/api/lanserve'); } catch (e) { if (el.isConnected) { el.textContent = ''; put(el, h('div.banner.err', icon('error'), h('div', e.message))); } return; }
  if (el !== box || !el.isConnected) return;
  el.textContent = '';
  put(el, h('p.body-m.muted', 'Let phones, tablets and other computers on your local network use your published agents: their hosted pages, the chat widget and the API with web keys. Everything else in Astrala stays on this computer only.'));
  if (!st.available) { put(el, h('div.banner.info', icon('info'), h('div', st.reason))); return; }
  put(el, warning(), controls(st), st.running ? addresses(st) : null, agents(st));
}

function warning() {
  return h('div.banner.warn.lan-warn', { role: 'note' }, icon('warning'),
    h('div', h('strong', 'Unencrypted, and open to everyone on the network. '),
      'Traffic is plain HTTP, so others on the same network could read it. Anyone on the network can open the hosted page of a published agent; the API still needs a web key. Turn this on only on networks you trust (not public Wi‑Fi).'));
}

async function save(patch, el) {
  if (el) el.disabled = true;
  try {
    await api('/api/lanserve', 'PUT', patch);
    toast(patch.enabled ? 'Serving published agents on the network' : 'Saved');
  } catch (e) { toastError(e); }
  refresh();
}

function controls(st) {
  const locked = st.from_env;
  const sw = switchRow('Serve published agents on the local network',
    st.running ? `Listening on port ${st.port}` : st.error ? st.error : 'Off', st.enabled && st.running,
    (on) => save({ enabled: on, port: Number(port.value) || st.default_port, interface: iface.value, extra_hosts: hostsOf() }),
    { disabled: locked, label: 'Serve published agents on the local network' });
  if (st.error) sw.classList.add('lan-error');
  const port = h('input', { type: 'number', min: 1024, max: 65535, value: st.port, disabled: locked, 'aria-label': 'Port' });
  const opts = [{ value: 'all', label: 'All network interfaces' },
    ...st.addresses.map((a) => ({ value: a.ip, label: `${a.ip}${a.iface ? ' (' + a.iface + ')' : ''}` })),
    { value: '127.0.0.1', label: '127.0.0.1 (this computer only, for testing)' }];
  if (!opts.some((o) => o.value === st.interface)) opts.push({ value: st.interface, label: `${st.interface} (not available now)` });
  const iface = select(opts, st.interface, null);
  iface.disabled = locked;
  iface.setAttribute('aria-label', 'Interface');
  const hosts = h('input', { type: 'text', value: (st.extra_hosts || []).join(', '), placeholder: 'e.g. assistant.home', spellcheck: 'false', disabled: locked, 'aria-label': 'Extra host names' });
  const hostsOf = () => hosts.value.split(/[\s,]+/).map((s) => s.trim()).filter(Boolean);
  const apply = h('button.btn.tonal', { disabled: locked, onclick: (e) => save({ enabled: st.enabled && st.running, port: Number(port.value), interface: iface.value, extra_hosts: hostsOf() }, e.currentTarget) }, 'Apply');
  return h('section.card.lan-card',
    sw,
    locked ? h('div.banner.info', icon('terminal'), h('div', 'Started from the command line (ASTRALA_AGENTS_LAN). Change it there.')) : null,
    h('div.lan-grid',
      field('Port', port, `Default ${st.default_port}. Astrala itself uses ${st.main_port}.`),
      field('Interface', iface, 'Where other devices can reach it.'),
      field('Extra host names', hosts, 'Names other devices use for this computer, besides its addresses and .local name.')),
    h('div.row.end', apply));
}

function copyBtn(text, label) {
  return h('button.icon-btn.small', { title: `Copy ${label}`, 'aria-label': `Copy ${label}`,
    onclick: async () => toast((await copyText(text)) ? 'Copied' : 'Could not copy') }, icon('content_copy'));
}

function addresses(st) {
  return h('section.card.lan-card',
    h('div.title-s', 'Reachable at'),
    st.hostname ? h('div.body-s.muted', `This computer's name on the network: ${st.hostname}`) : null,
    h('ul.lan-urls', ...st.urls.map((u) => h('li', h('code', u), copyBtn(u, 'address')))),
    st.addresses.length ? null : h('div.body-s.muted', 'No network address found: is this computer connected to a network?'));
}

function agents(st) {
  const card = h('section.card.lan-card', h('div.title-s', 'Published agents'));
  if (!st.agents.length) {
    put(card, h('div.body-m.muted', 'Nothing is published yet. Open an agent in Agent Studio, go to its Publish tab and press Publish; turn on its hosted page there to give it a page people can open.'));
    return card;
  }
  if (!st.running) put(card, h('div.body-s.muted', 'Turn the switch on to see the network links.'));
  for (const a of st.agents) {
    const link = a.links[0];
    put(card, h('div.lan-agent',
      h('div.row.gap8', icon('smart_toy'), h('div.title-s.grow', a.name), h('code.body-s', a.slug)),
      link ? h('div.lan-links',
        a.page_enabled
          ? h('div.lan-link', h('span.lab', 'Hosted page'), h('code', link.page), copyBtn(link.page, 'hosted page link'))
          : h('div.lan-link', h('span.lab', 'Hosted page'), h('span.muted', 'off (turn it on in the Publish tab)')),
        h('div.lan-link', h('span.lab', 'API'), h('code', link.api), copyBtn(link.api, 'API address')),
        h('div.lan-link', h('span.lab', 'OpenAI base URL'), h('code', link.openai), copyBtn(link.openai, 'OpenAI base URL'))) : null));
  }
  return card;
}
