// Overlays that open from anywhere (Settings, the command palette, the shortcut sheet, the tour), loaded on first use.

export async function openSettings(section) { (await import('../settings.js')).openSettings(section); }
export async function openPalette() { (await import('../palette.js')).openPalette(); }
export async function openShortcuts() { (await import('../tour.js')).openShortcutSheet(); }
export function startTour(force) { import('../tour.js').then((m) => m.startTour({ force })).catch((e) => console.error(e)); }
export async function openWhatsNew() { (await import('../tour.js')).openWhatsNew(); }
