// Settings → Memory and skills: the section itself - whose items are shown (personal or one project) and the tabs.
// Each tab is a file in memory/: facts, skills, custom slash commands and (administrators) hooks.
// Backend: astrala/features/workspace.py.

import { h, api, put } from '../core.js';
import { select, tabs } from '../ui.js';
import { isAdvanced } from '../mode.js';
import { failed, intro, isAdmin, loading, sectionView } from './parts.js';
import { factsPane } from './memory/facts.js';
import { skillsPane } from './memory/skills.js';
import { commandsPane } from './memory/commands.js';
import { hooksPane } from './memory/hooks.js';

const PANES = { memory: factsPane, skills: skillsPane, commands: commandsPane, hooks: hooksPane };
const INTRO = {
  memory: 'Facts Astrala remembers and uses in your chats. Add one here, or ask a chat to remember it.',
  skills: 'Instructions the model reads when a task calls for them, such as how you like release notes written.',
  commands: 'Prompts you run by typing /name in a chat.',
  hooks: 'Programs that run before or after tool calls, or when a chat turn starts and stops.',
};
let tab = 'memory'; let scope = ''; let projects = [];

const view = sectionView({ cls: 'ws-sec', css: ['projects'], build });
export const section = {
  id: 'memory', label: 'Memory and skills', icon: 'neurology', onMode: view.onMode,
  render() {
    const wanted = sessionStorage.getItem('astrala.ws.scope');
    if (wanted !== null) { scope = wanted; sessionStorage.removeItem('astrala.ws.scope'); }
    return view.render();
  },
};

/** What every tab needs: the scope, its name, query strings for it, and a way to draw the tab again. */
const context = (redraw) => ({
  scope, redraw,
  scopeName: scope ? `project ${(projects.find((p) => p.id === scope) || {}).name || ''}` : 'personal memory',
  qs: (extra = {}) => new URLSearchParams({ ...(scope ? { project: scope } : {}), ...extra }).toString(),
});

/** Is there something in a tab that Simple mode leaves out? If that cannot be told, show the tab. */
const uses = (path, count) => api(path).then((r) => count(r) > 0, () => true);

async function build() {
  projects = (await api('/api/workspace/projects')).projects;
  if (scope && !projects.some((p) => p.id === scope)) scope = '';
  const adv = isAdvanced();
  const [commands, hooks] = await Promise.all([
    adv || tab === 'commands' || uses('/api/workspace/commands?' + context().qs(), (r) => r.commands.length),
    isAdmin() && (adv || tab === 'hooks' || uses('/api/workspace/hooks', (r) => r.hooks.length)),
  ]);
  const items = [{ id: 'memory', label: 'Memory', icon: 'neurology' }, { id: 'skills', label: 'Skills', icon: 'school' },
    commands ? { id: 'commands', label: 'Commands', icon: 'terminal' } : null, hooks ? { id: 'hooks', label: 'Hooks', icon: 'hub' } : null].filter(Boolean);

  const lead = intro(INTRO[tab]);
  const pane = h('div.col.gap12.ws-pane');
  let turn = 0;
  const draw = async () => {
    const mine = ++turn; const id = tab;
    let nodes;
    try { nodes = await PANES[id](context(draw)); } catch (e) { nodes = failed(e, draw); }
    if (mine !== turn) return;
    lead.textContent = INTRO[id];
    pane.replaceChildren(); put(pane, nodes);
  };
  const scopeSel = adv || projects.length ? select([{ value: '', label: 'Personal (all chats)' }, ...projects.map((p) => ({ value: p.id, label: `Project: ${p.name}` }))], scope,
    (v) => { scope = v; view.refresh({ keepInput: false }); }, 'input.dense#ws-scope') : null;
  if (scopeSel) scopeSel.setAttribute('aria-label', 'Scope');
  await draw();
  return [h('div.ws-top', tabs(items, tab, (id) => { tab = id; pane.replaceChildren(loading()); draw(); }), h('span.grow'), scopeSel), lead, pane];
}
