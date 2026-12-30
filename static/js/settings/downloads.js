// Settings → Downloads: where models are stored and the Hugging Face token for gated repositories.

import { h, S, patchSettings } from '../core.js';
import { toast, field } from '../ui.js';
import { redrawSettings } from '../settings.js';

export const section = {
  id: 'downloads', label: 'Downloads', icon: 'cloud_download', onMode() {},   // the same in both modes
  render() {
    const dir = h('input.mono', { type: 'text', value: S.settings.download_dir || '', placeholder: '~/.cache/huggingface/hub (shared Hugging Face cache)', spellcheck: 'false' });
    dir.addEventListener('change', () => patchSettings({ download_dir: dir.value.trim() }, true));
    const token = h('input', { type: 'password', placeholder: S.settings.has_hf_token ? 'A token is saved (type to replace)' : 'hf_…', autocomplete: 'off' });
    return h('div.col.gap16',
      h('div.card.outlined.col', field('Download folder', dir, 'Where new models are stored, in Hugging Face cache layout. Empty uses the shared cache so other apps can use the same files. Astrala always lists models from the shared cache too.')),
      h('div.card.outlined.col', field('Hugging Face access token', token, 'Only needed for gated or private repos. Stored in data/config.json on this Mac and never shown again.'),
        h('div.row', h('span.grow'), S.settings.has_hf_token ? h('button.btn.small.text.danger', { onclick: async () => { await patchSettings({ hf_token: '' }, true); toast('Token removed'); redrawSettings(); } }, 'Remove token') : null,
          h('button.btn.small.tonal', { onclick: async () => { if (!token.value.trim()) return; await patchSettings({ hf_token: token.value.trim() }, true); toast('Token saved'); redrawSettings(); } }, 'Save token'))));
  },
};
