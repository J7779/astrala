// Create page: a tab each for images, video, music and transcription. This file is the shell; every tab is a module in
// create/ that exports { id, label, icon, order, available?(), mount(el), hide?(), redraw?() }:
//   mount(el)  draw into a new box, each time the tab comes on screen (what was typed is kept by the module);
//   hide()     the tab or the page left the screen: stop polling;
//   redraw()   the mode changed (Simple or Advanced): lay the controls out again.
// What they share: create/jobs.js (jobs, progress), gallery.js, setup.js (first download) and form.js.

import { h, put, on, loadCss } from '../core.js';
import { toastError, tabs } from '../ui.js';
import image from './create/image.js';
import transcribe from './create/transcribe.js';

const MORE = ['video', 'audio'];   // tabs that a server may not offer; one that fails to load is left out
const all = [image, transcribe];
let root; let body; let tab = 'image';

const current = () => all.find((x) => x.id === tab);

export async function mount(el) {
  root = el;
  loadCss('/static/css/create.css');
  for (const name of MORE) {
    try {
      const x = (await import(`./create/${name}.js`)).default;
      if (!x.available || await x.available()) all.push(x);
    } catch (e) { /* not installed */ }
  }
  all.sort((a, b) => a.order - b.order);
  const bar = tabs(all.map(({ id, label, icon }) => ({ id, label, icon })), tab, (id) => { leave(); tab = id; draw(); });
  body = h('div.create-body');
  put(root, h('div.page-scroll', h('div.page-inner.create-page',
    h('header.page-head', h('div.grow', h('h1.headline', 'Create'), h('p.body-m.muted', 'Make images, video clips and music on this Mac, and turn speech back into text. Everything you make stays in your own gallery.'))),
    bar, body)));
}

export function show() { draw(); }
export function hide() { leave(); }

function leave() { const x = current(); if (x.hide) x.hide(); }

function draw() {
  const x = current();
  const box = h('div.create-ext', { dataset: { tab: x.id } });
  body.replaceChildren(box);
  Promise.resolve(x.mount(box)).catch(toastError);
}

on('settings', () => { if (root && !root.hidden) draw(); });
on('mode', () => { if (!root || root.hidden) return; const x = current(); if (x.redraw) x.redraw(); else draw(); });
