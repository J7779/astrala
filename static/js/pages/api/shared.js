// Shared by the API page modules: who is looking, the APIs a key can use, and the page's own state.

import { BOOT } from '../../core.js';

export const SURFACES = ['openai', 'anthropic', 'ollama', 'responses'];
export const isAdmin = () => !BOOT.me || BOOT.me.role === 'admin';
export const isServer = () => (BOOT.config && BOOT.config.mode) === 'server';
/** `keys`: the last answer of GET /api/apikeys; `full`: every control is shown (Advanced mode, or "More options");
 *  `redraw()` draws the open view again. `full` and `redraw` are set by api.js. */
export const page = { keys: null, full: false, redraw: () => {} };
