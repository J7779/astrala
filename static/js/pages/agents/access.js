// Who may do what in the Agent Studio, and the short way to its routes. The server enforces all of it either way.

import { BOOT } from '../../core.js';
import * as appMod from '../../app.js';

export const go = (path) => appMod.go(path);
export const talk = (id) => go(`/agents/${id}/chat`);
/** Open a chat with an agent on the Code page, or `fallback` in a build without it. */
export const chatWith = (id, fallback) => (typeof appMod.chatWith === 'function' ? appMod.chatWith(id) : fallback());

const serverMode = () => !!(BOOT.config && BOOT.config.mode === 'server');
const me = () => BOOT.me || {};
/** May this account change agents at all (builder or admin; everyone in local mode)? */
export const isBuilder = () => !serverMode() || !!(me().is_builder || me().is_admin);
/** May this account edit this agent (list entry or full agent)? Mirrors access.can_edit_agent on the server. */
export const canEdit = (a) => !!a && !a.read_only && (!serverMode() || !!me().is_admin || (!!me().is_builder && (a.mine === true || a.owner_id === me().id)));
export const canCode = () => !serverMode() || !!me().is_admin;
