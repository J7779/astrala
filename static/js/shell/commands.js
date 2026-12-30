// What the app shell adds to the command palette (palette.js): every page, Advanced mode, themes, the tour and more.
// Same entries in both modes, so everything can be found from here.

import { t } from '../i18n.js';
import { savePrefs } from '../prefs.js';
import { isAdvanced, setAdvanced } from '../mode.js';
import { toast } from '../ui.js';
import { go, pageHref } from './router.js';
import { NAV, navOrder } from './nav.js';
import { openMoreSheet } from './nav-sheet.js';
import { applyAppearance } from './theme.js';
import { canInstall, promptInstall } from './pwa.js';
import { lockInfo, lockNow } from './lock.js';
import { openSettings, openWhatsNew, startTour } from './overlays.js';

export const pageCommands = () => navOrder().map((p) => ({ label: t('nav.go_to', { page: t('nav.' + p) }), icon: NAV[p].icon, hint: 'g ' + NAV[p].key, run: () => go('/' + pageHref(p)) }));

export function modeCommand() {
  const next = !isAdvanced();
  return { label: t(next ? 'mode.turn_on' : 'mode.turn_off'), sub: t(next ? 'mode.turn_on_hint' : 'mode.turn_off_hint'), icon: 'toggle_on',
    run: () => { setAdvanced(next); toast(t(next ? 'mode.is_on' : 'mode.is_off')); } };
}

export function shellCommands() {
  const items = [{ label: t('nav.customize'), icon: 'tune', run: () => openMoreSheet(true) }];
  for (const id of ['default', 'midnight', 'aurora', 'solar', 'contrast']) items.push({ label: `${t('appx.preset')}: ${t('preset.' + id)}`, icon: 'palette', run: () => { savePrefs({ preset: id }); applyAppearance(); } });
  items.push({ label: t('appx.tour'), icon: 'flag', run: () => startTour(true) });
  items.push({ label: t('appx.whatsnew'), icon: 'auto_awesome', run: openWhatsNew });
  items.push({ label: t('appx.language'), icon: 'translate', run: () => openSettings('appx') });
  if (canInstall()) items.push({ label: t('pwa.install'), icon: 'download', run: promptInstall });
  if (lockInfo().enabled) items.push({ label: t('lock.lock_now'), icon: 'lock', run: lockNow });
  return items;
}
