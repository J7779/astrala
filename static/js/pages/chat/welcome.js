// The empty state: what to do first, and a few starters.

import { h, icon, S, modKey } from '../../core.js';
import { avatar } from '../../ui.js';
import { go } from '../../app.js';
import { tilde } from '../../code-env.js';
import { isAdvanced } from '../../mode.js';
import { C, currentAgent, effectiveModel, hasTool, hostOk, hub, isCode } from './state.js';
import { changeFolder } from './chats.js';

const DEFAULT_STARTERS = [
  'Look through my working folder and tell me what is there.',
  'Search the web for this week’s technology news and summarise it.',
  'Write a Python script that prints the 20 largest files in my home folder, save it, and run it.',
];
// Code page (codetab): starters for work in the chosen folder; shown only when the file tools exist.
const CODE_STARTERS = [
  'Explain how this project is organised and how to run it.',
  'Run the tests, find what fails and fix it.',
  'Review the uncommitted changes and point out bugs or risky edits.',
  'Add a short section to the README describing how to set the project up.',
];
// For accounts and set-ups without tools: things any model can do from its own knowledge.
const PLAIN_STARTERS = [
  'Explain how a language model works, in plain words.',
  'Help me plan my week: ask me what I need to get done.',
  'Give me five ideas for a quiet weekend at home.',
];
const SIMPLE_STARTERS = 3;

const mark = (size) => h('img.welcome-mark', { src: '/static/brand/mark.svg', alt: '', width: size, height: size });
const starterCards = (list) => (list.length ? h('div.starters', list.map((t) => h('button.card.outlined.action', { onclick: () => hub.submit(t) }, h('span.body-m', t), icon('arrow_forward', 's18')))) : null);
/** Without a model nothing works, so it comes first: choose one, or get one when there is none at all. */
function modelButton() {
  if (effectiveModel() || (S.status || {}).offline) return null;
  const none = !S.models.some((m) => !m.embedding && !m.missing);
  return none && hostOk() ? h('button.btn.filled.cx-get-model', { onclick: () => go('/models') }, icon('cloud_download'), 'Get a model')
    : h('button.btn.tonal.cx-get-model', { 'aria-haspopup': 'menu', onclick: hub.openModelMenu }, icon('deployed_code'), 'Choose a model');
}
const tips = (files) => h('div.welcome-tips.body-s.muted', h('span', h('span.kbd', '/'), ' commands'), files ? h('span', h('span.kbd', '@'), ' mention a file') : null, h('span.adv-only', h('span.kbd', `${modKey} K`), ' command palette'));

export function emptyState() {
  const a = currentAgent(); const advanced = isAdvanced();
  // say only what this account can do (S.tools lists the tools its role has)
  const files = hasTool('read_file', 'list_directory'); const term = hasTool('run_command'); const web = hasTool('web_search', 'web_fetch');
  const kinds = [files ? 'files' : null, term ? 'the terminal' : null, web ? 'the web' : null].filter(Boolean);
  const need = [hasTool('list_directory'), web, hasTool('write_file') && term];
  const general = () => { const list = DEFAULT_STARTERS.filter((_, i) => need[i]); return list.length ? list : PLAIN_STARTERS; };
  const temp = C.chat && C.chat._temporary;
  if (isCode() && !temp) {       // codetab: the Code page's empty state: the folder, then starters for code work
    const cwd = C.chat && C.chat.cwd;
    // Simple mode: a few, and work on a project only once its folder is chosen
    const starters = advanced ? (files ? CODE_STARTERS : general()) : (files && cwd ? CODE_STARTERS : general()).slice(0, SIMPLE_STARTERS);
    return h('div.welcome.code-welcome', mark(72),
      h('h1.display', 'What shall we build?'),
      modelButton(),
      h('div.code-empty-folder',
        cwd ? [h('div.row.gap8', icon('folder_open', 's20'), h('span.mono', { title: cwd }, tilde(cwd))),
          h('button.btn.text.small#code-change-folder', { onclick: () => changeFolder() }, icon('folder'), 'Change folder')]
          : [h('p.body-l.muted', 'A task works in one folder: the agent reads, edits and runs commands there.'),
            h('button.btn.' + (effectiveModel() ? 'filled' : 'tonal') + '#code-pick-folder', { onclick: () => changeFolder() }, icon('folder_open'), 'Choose a folder')]),
      starterCards(starters), tips(files));
  }
  return h('div.welcome', a ? avatar(a, 'large') : mark(88),
    h('h1.display', temp ? 'Temporary chat' : a ? a.name : 'What shall we explore?'),
    h('p.body-l.muted', temp ? 'Nothing in this conversation is saved. It is gone when you reload or start another chat.'
      : a ? (a.description || 'A studio agent.') : kinds.length ? `Local models, with tools for ${kinds.length > 1 ? kinds.slice(0, -1).join(', ') + ' and ' + kinds.at(-1) : kinds[0]}.` : 'Chat with local models.'),
    modelButton(),
    starterCards(a ? (a.starters || []) : general()), tips(files && hostOk()));
}
