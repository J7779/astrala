// Settings → About: version, help, and the technical details of this copy.

import { h, icon, S, modKey } from '../core.js';
import { topDialog } from '../ui.js';
import { t } from '../i18n.js';
import { openShortcuts, startTour } from '../app.js';
import { advancedPart, syncAdvanced } from './shell-parts.js';

export const section = {
  id: 'about', label: 'About', icon: 'info', onMode: syncAdvanced,
  render() {
    const st = S.status || {};
    const days = S.settings.retention_days ?? st.retention_days ?? 28;
    return h('div.col.gap16',
      h('div.card.filled.row', h('img', { src: '/static/brand/icon.svg', width: 64, height: 64, alt: '' }),
        h('div.grow', h('div.title-l', 'Astrala'), h('div.body-m.muted', `${st.tagline || 'Local models, charted by starlight'} · version ${st.version || ''}`))),
      advancedPart(h('div.card.outlined', h('div.kv', h('span', 'llama.cpp runtime'), h('b', st.llama_runtime || 'not found'), h('span', 'System memory'), h('b', st.system_memory ? `${st.system_memory.total_gb} GB` : '–'),
        h('span', 'Retention'), h('b', days === 0 ? 'Forever' : `${days} days`), h('span', 'API'), h('b.mono', `${location.origin}/v1/chat/completions`))), () => !st.llama_runtime),   // a missing runtime is always shown
      h('div.row.wrap', h('button.btn.tonal', { onclick: () => openShortcuts() }, icon('keyboard'), 'Keyboard shortcuts'),
        h('button.btn.tonal', { onclick: () => { topDialog()?.close(); startTour(true); } }, icon('flag'), t('appx.tour')),
        h('button.btn.tonal', { onclick: () => import('../tour.js').then((m) => m.openWhatsNew()) }, icon('auto_awesome'), t('appx.whatsnew'))),
      h('span.body-s.muted', `${modKey} K opens the command palette from anywhere.`));
  },
};
