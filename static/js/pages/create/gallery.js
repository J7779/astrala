// Create page: the account's own images, clips and audio. One paged list for all three, with the actions they share.

import { h, icon, api, put } from '../../core.js';
import { toast, toastError, confirmDialog } from '../../ui.js';

/** Save a file the server already holds. */
export function download(href, name) {
  const a = h('a', { href, download: name });
  document.body.append(a); a.click(); a.remove();
}

/** Arrow keys, Home and End move between the tiles of a grid; Tab still reaches each one. */
function arrowKeys(e) {
  const tiles = [...e.currentTarget.querySelectorAll('figure > button')];
  const at = tiles.indexOf(e.target.closest('button'));
  if (at < 0 || e.metaKey || e.ctrlKey || e.altKey) return;
  const cols = tiles.filter((t) => t.getBoundingClientRect().top === tiles[0].getBoundingClientRect().top).length;
  const to = { ArrowRight: at + 1, ArrowLeft: at - 1, ArrowDown: at + cols, ArrowUp: at - cols, Home: 0, End: tiles.length - 1 }[e.key];
  if (to == null || !tiles[to]) return;
  e.preventDefault();
  tiles[to].focus();
}

/**
 * url: the list; items: the name of its array; size: page size; grid: class of the container; tile(item): one entry;
 * empty(): shown when there is nothing; noun: 'images'; what: 'image'; append: "Show more" instead of pages.
 */
export function pagedGallery({ url, items, size, grid, tile, empty, noun, what, heading, append = false }) {
  let offset = 0; let list = []; let total = 0;
  const count = h('span.body-s.muted');
  const box = h('div.' + grid, append ? null : { onkeydown: arrowKeys });
  const more = h('div.create-more');
  const head = h('h2.title-m.create-gal-head', { tabindex: '-1' }, heading + ' ', count);

  async function load(from = offset) {
    let r;
    try { r = await api(`${url}?offset=${from}&limit=${size}`); } catch (e) {
      if (append) { toastError(e); return; }
      r = {};
    }
    offset = append ? 0 : from;
    list = append && from ? [...list, ...r[items]] : r[items] || [];
    total = r.total || 0;
  }
  const turnTo = async (from, label) => {
    await load(from); draw();
    (more.querySelector(`[aria-label="${label}"]:not(:disabled)`) || head).focus();
  };
  const pageButton = (label, name, from, off) => h('button.icon-btn', { title: label, 'aria-label': `${label} ${noun}`, disabled: off, onclick: () => turnTo(from, `${label} ${noun}`) }, icon(name));

  function draw() {
    box.textContent = ''; more.textContent = '';
    count.textContent = String(total);
    if (!list.length) { put(box, empty()); return; }
    put(box, list.map(tile));
    if (append) {
      if (total > list.length) put(more, h('button.btn.text', { onclick: async () => { const at = list.length; await load(at); draw(); box.children[at]?.querySelector('a, button')?.focus(); } }, 'Show more'));
      return;
    }
    const pages = Math.ceil(total / size); const cur = Math.floor(offset / size) + 1;
    if (pages > 1) {
      put(more, h('div.row.gap8.create-pages',
        pageButton('Newer', 'chevron_left', offset - size, cur <= 1), h('span.body-s', `Page ${cur} of ${pages}`), pageButton('Older', 'chevron_right', offset + size, cur >= pages)));
    }
  }

  return {
    nodes: [head, box, more], load, draw,
    async newest() { await load(0); draw(); },
    /** Ask, delete, and move the focus to the neighbour. Resolves true when the item was deleted. */
    async remove(item, before) {
      const where = append ? 'your library' : 'your gallery and from disk';
      if (!await confirmDialog({ title: `Delete this ${what}?`, message: `It is removed from ${where}.`, confirm: 'Delete', danger: true })) return false;
      if (before) before();
      const at = list.findIndex((x) => x.id === item.id);
      try {
        await api(`${url}/${item.id}`, 'DELETE');
        toast('Deleted');
        await load(append ? 0 : offset);
        if (!list.length && offset) await load(Math.max(0, offset - size));
        draw();
        (box.children[Math.min(Math.max(at, 0), list.length - 1)]?.querySelector('button, a') || head).focus();
      } catch (e) { toastError(e); }
      return true;
    },
  };
}
