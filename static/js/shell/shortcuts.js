// Global keyboard shortcuts (listed for people in tour.js, openShortcutSheet).

import { $, S, emit, isMac } from '../core.js';
import { topDialog, closeMenu } from '../ui.js';
import { go, newTask, pageHref } from './router.js';
import { toggleTheme } from './theme.js';
import { openPalette, openSettings, openShortcuts } from './overlays.js';
import { NAV, navEligible, railPages } from './nav.js';
import { closeMoreSheet } from './nav-sheet.js';

let gPending = 0;   // when `g` was pressed: the next letter jumps to a page

window.addEventListener('keydown', (e) => {
  const mod = isMac ? e.metaKey : e.ctrlKey;
  const typing = /^(INPUT|TEXTAREA|SELECT)$/.test(e.target.tagName) || e.target.isContentEditable;
  if (mod && e.key.toLowerCase() === 'k') { e.preventDefault(); openPalette(); return; }
  if (mod && e.key === ',') { e.preventDefault(); openSettings(); return; }
  if (mod && e.key === '/') { e.preventDefault(); openShortcuts(); return; }
  if (mod && e.shiftKey && e.key.toLowerCase() === 'o') { e.preventDefault(); newTask(); return; }
  if (mod && e.shiftKey && e.key.toLowerCase() === 'l') { e.preventDefault(); toggleTheme(); return; }
  if (mod && !e.shiftKey && /^[1-5]$/.test(e.key) && !typing) { e.preventDefault(); const p = railPages()[+e.key - 1]; if (p) go('/' + pageHref(p)); return; }
  if (e.key === 'Escape') {   // an open menu, the More sheet and the palette take the key themselves while they have the focus
    if ($('.nav-sheet')) { closeMoreSheet(); return; }
    if ($('.menu')) { closeMenu(); return; }
    const d = topDialog();
    if (d) { if (d.dismissable) d.close(); return; }
    emit('escape');
    return;
  }
  if (e.key === '/' && !typing && !mod && S.page === 'chat') { e.preventDefault(); emit('focus-composer'); }
  if (!typing && !mod && !e.altKey && !e.ctrlKey && !e.metaKey) {
    const k = e.key.toLowerCase();
    if (gPending && Date.now() - gPending < 1500) {
      gPending = 0;
      const page = Object.keys(NAV).find((p) => NAV[p].key === k);
      if (page && navEligible(page)) { e.preventDefault(); go('/' + pageHref(page)); }
      return;
    }
    if (k === 'g' && !e.shiftKey && !topDialog() && !$('.nav-sheet')) gPending = Date.now();
  }
});
