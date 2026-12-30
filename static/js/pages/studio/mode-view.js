// Simple / Advanced mode inside the Agent Studio tabs. Forms are not rebuilt when the mode changes, so what somebody
// typed and has not saved yet survives: advanced parts carry the class `adv-only` (css/tokens.css hides it in Simple
// mode) unless they hold a value that matters.

import { on } from '../../core.js';
import { isAdvanced } from '../../mode.js';

/** Mark a node as an advanced part. While `inUse()` is true (a non-default value) it shows in Simple mode too. */
export function advPart(node, inUse = null) {
  node.classList.add('adv-part');
  node._inUse = inUse;
  node.classList.toggle('adv-only', !(inUse && inUse()));
  return node;
}
/** Ask the advanced parts below `root` again whether they are in use. */
export function refreshParts(root) {
  for (const n of root.querySelectorAll('.adv-part')) n.classList.toggle('adv-only', !(n._inUse && n._inUse()));
}

const live = new Map();   // view name -> its unsubscribe function
/** Run `fn` when the mode changes, while `el` is on the page. One listener per view name: a view that is drawn again
 *  replaces its own, so nothing piles up although the studio tabs have no unmount hook. */
export function onMode(name, el, fn) {
  live.get(name)?.();
  let seen = isAdvanced();
  const off = on('mode', () => {
    if (!el.isConnected) { off(); return; }
    if (seen !== isAdvanced()) { seen = isAdvanced(); fn(seen); }
  });
  live.set(name, off);
}
