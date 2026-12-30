// Create page tab "Transcribe": an audio file to text with the speech-to-text model chosen in Settings.

import { h, icon, put, copyText } from '../../core.js';
import { advancedOnly } from '../../mode.js';
import { toastError, field, progress, emptyState } from '../../ui.js';
import { mediaStatus, transcribe } from '../../media.js';

async function mount(el) {
  const stt = (await mediaStatus(true).catch(() => null))?.stt;
  if (!el.isConnected) return;
  if (!stt?.available) { put(el, h('div.card.outlined', emptyState('mic', 'No speech-to-text model', 'Download one in Settings → Voice & images.'))); return; }
  const file = h('input', { type: 'file', accept: 'audio/*', 'aria-label': 'Audio file' });
  const out = h('div.create-transcript', { 'aria-live': 'polite' });
  const button = h('button.btn.filled', { onclick: async () => {
    const f = file.files[0]; if (!f) { file.click(); return; }
    button.disabled = true; out.replaceChildren(progress(null));
    try {
      const text = await transcribe(f, f.name);
      out.replaceChildren(h('p.body-m.create-text', text || '(no speech found)'), h('button.btn.text', { onclick: () => copyText(text) }, icon('content_copy'), 'Copy'));
    } catch (e) { out.textContent = ''; toastError(e); } finally { button.disabled = false; }
  } }, icon('text_snippet'), 'Transcribe');
  put(el, h('div.card.outlined.create-form', field('Audio file (WAV, MP3, FLAC, M4A)', file),
    h('div.row.gap8.create-actions', h('span.grow', advancedOnly(() => h('span.body-s.muted', stt.model || ''))), button), out));
}

export default { id: 'listen', label: 'Transcribe', icon: 'mic', order: 60, mount };
