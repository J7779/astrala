// The app lock form (local mode): a passphrase on start and after idle time. Used by Data and privacy and by
// App & appearance extras. Backend: /api/appx/lock.

import { h, put, icon, api } from '../core.js';
import { toast, toastError, switchRow, field } from '../ui.js';
import { t } from '../i18n.js';
import { refreshLock } from '../app.js';

/** onState(status) is called with the lock's status whenever it is read. */
export function lockCard(onState) {
  const box = h('div.col.gap8');
  const draw = async () => {
    const st = await refreshLock();
    if (onState) onState(st);
    box.textContent = '';
    const cur = h('input.input', { type: 'password', autocomplete: 'current-password', placeholder: t('lock.current') });
    const pw = h('input.input', { type: 'password', autocomplete: 'new-password', placeholder: t('lock.passphrase') });
    const idle = h('input.input', { type: 'number', min: '0', max: '1440', value: String(st.idle_minutes ?? 15) });
    let onStart = st.on_start !== false;
    const save = async (patch) => {
      try {
        await api('/api/appx/lock', 'PUT', { ...(st.enabled ? { current: cur.value } : {}), ...patch });
        toast(t('appx.saved')); draw();
      } catch (e) { toastError(e); }
    };
    put(box, h('div.body-s.muted', t('lock.hint')),
      st.enabled ? field(t('lock.current'), cur) : null,
      field(st.enabled ? t('lock.new_passphrase') : t('lock.passphrase'), pw),
      field(t('lock.idle'), idle),
      switchRow(t('lock.on_start'), null, onStart, (v) => { onStart = v; }),
      h('div.row.gap8.wrap',
        h('button.btn.small.filled', { type: 'button', onclick: () => save({ enabled: true, idle_minutes: +idle.value || 0, on_start: onStart, ...(pw.value ? { passphrase: pw.value } : {}) }) },
          icon('lock'), t(st.enabled ? 'lock.save' : 'lock.enable')),
        st.enabled ? h('button.btn.small.text', { type: 'button', onclick: () => save({ enabled: false }) }, t('lock.disable')) : null,
        st.enabled ? h('button.btn.small.tonal', { type: 'button', onclick: async () => { await api('/api/appx/lock/lock', 'POST'); location.assign('/lock'); } }, icon('lock'), t('lock.lock_now')) : null));
  };
  draw().catch(() => put(box, h('div.body-s.muted', '—')));
  return box;
}
