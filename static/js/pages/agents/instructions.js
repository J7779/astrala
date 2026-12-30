// Instructions tab: the agent's system prompt. (In Simple mode the Overview form edits the same text.)

import { h } from '../../core.js';
import { bind } from './draft.js';

export const tab = {
  id: 'instructions', label: 'Instructions', icon: 'edit_note', shown: () => false,
  render(A) {
    const ta = bind(A, 'instructions', h('textarea.instructions', { rows: 20, 'aria-label': 'Instructions', placeholder: 'You are …\n\nDescribe the role, what the agent should and should not do, the tone, and how to use its tools and knowledge.' }));
    ta.value = A.instructions;
    return h('div.col.gap8', h('p.body-m.muted', 'The agent’s system prompt. A chat can still override it for itself from the inspector.'), ta,
      h('div.body-s.muted', 'Rules files (AGENTS.md / CLAUDE.md) in the working directory, the environment summary and any matched topic or knowledge excerpts are added after these instructions.'));
  },
};
