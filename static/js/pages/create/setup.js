// Create page: setting up a model for the first time. One card says what is downloaded, how large it is and where it
// goes; nothing starts before its button is pressed. Shared by image, video and music.

import { h, icon, api, bytes, put } from '../../core.js';
import { isAdvanced } from '../../mode.js';
import { toast, toastError, emptyState } from '../../ui.js';
import { go } from '../../app.js';

const WHERE = 'the shared model cache on this computer';

/** The pinned files of a family, from the server's `bundle` (administrators only). */
export function withFiles(family, bundle) {
  const files = (bundle || []).filter((b) => b.family === family.id);
  return { ...family, files, done: files.length > 0 && files.every((b) => b.installed), todo: files.filter((b) => !b.installed).reduce((a, b) => a + b.size, 0) || family.size };
}

/**
 * A family: { id, label, sub, size, todo, done, tested, files: [{ role, repo, path, size, installed }], state, busy }.
 * `lead` is the suggested one: its button names it (`name`, else the label).
 */
function familyRow(f, start, lead) {
  const left = f.files.filter((b) => !b.installed).length;
  const list = h('ul.create-bundle', f.files.map((b) => h('li', icon(b.installed ? 'check_circle' : 'download', 's16'), ` ${b.role ? b.role + ': ' : ''}${b.repo}/${b.path}${b.size ? ` (${bytes(b.size)})` : ''}`)));
  return h('section.create-family' + (lead ? '.lead' : ''), { dataset: { family: f.id }, 'aria-label': f.label },
    h('div.row.gap8', h('div.grow', h('div.title-s', f.label, f.tested === false ? h('span.create-tag', 'not tested') : null),
      h('div.body-s.muted', [f.sub, bytes(f.size)].filter(Boolean).join(' · '))),
    f.done ? h('span.body-s.create-ok', icon('check_circle', 's16'), ' Downloaded')
      : f.busy || !start ? null
        : h('button.btn.' + (lead ? 'filled' : 'tonal'), { onclick: () => start(f), 'aria-label': `Download ${f.name || f.label}, ${bytes(f.todo)}` }, icon('download'), lead ? `Download ${f.name || f.label}` : `Download ${bytes(f.todo)}`)),
    f.state ? h('p.body-s.create-state', { role: 'status' }, f.state) : null,
    lead && !f.done && start ? h('p.body-s', `Downloads ${bytes(f.todo)}${left ? ` in ${left} ${left === 1 ? 'file' : 'files'}` : ''} from Hugging Face to ${WHERE}. Check that you have the space. Nothing starts until you press Download.`) : null,
    f.files.length ? h('details', { open: isAdvanced() }, h('summary.body-s', 'Files'), list) : null);
}

export const familyRows = (families, start) => h('div.create-families', families.map((f) => familyRow(f, start)));
export const WHERE_NOTE = `Each model downloads a pinned set of files from Hugging Face to ${WHERE}. Files that models share are downloaded once. Follow or cancel the downloads on the Models page.`;

/**
 * iconName, title, text: the empty state; found: models on disk that miss files; families: see familyRow, the suggested
 * one first; start(family): begin the download, or null when only an administrator may; engine: a node or null;
 * here: the progress shows on this card (music) rather than on the Models page.
 */
export function setupCard({ iconName, title, text, found = [], families, start, engine, here = false }) {
  const card = h('div.card.outlined.create-setup', emptyState(iconName, title, text), engine);
  if (found.length) put(card, h('p.body-s.muted', `Found ${found.map((m) => m.label).join(', ')} — missing: ${[...new Set(found.flatMap((m) => m.missing || []))].join(', ')}.`));
  const [first, ...rest] = families;
  if (!first) return card;
  put(card, h('div.create-families', familyRow(first, start, true)));
  if (rest.length) {
    put(card, isAdvanced() ? familyRows(rest, start)
      : h('details.create-others', h('summary.body-m', `Other models (${rest.length})`), familyRows(rest, start)));
  }
  if (start) put(card, h('div.row.gap8.create-actions', h('span.grow.body-s.muted', here ? 'The download continues in the background; its progress shows here.' : 'Downloads continue in the background. Follow or cancel them on the Models page.'), h('button.btn.text', { onclick: () => go('/models') }, 'Open Models')));
  return card;
}

/** Start the downloads of a family. Resolves true when the server accepted. */
export async function startSetup(path, body, said) {
  try {
    const r = await api(path, 'POST', body);
    toast(said || `${(r.downloads || []).length} download(s) started; follow them on the Models page.`);
    return true;
  } catch (e) { toastError(e); return false; }
}
