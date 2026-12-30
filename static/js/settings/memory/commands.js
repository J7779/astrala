// Settings → Memory and skills → Commands: Markdown templates that run as /name in a chat.

import { h, icon, api } from '../../core.js';
import { dialog, field } from '../../ui.js';
import { attempt, iconBtn, removeBtn } from '../parts.js';

export async function commandsPane(ctx) {
  const data = await api('/api/workspace/commands?' + ctx.qs());
  const folder = data.commands.filter((c) => c.source === 'folder');
  const usage = (c) => '/' + c.name + c.arguments.map((a) => ` <${a}>`).join('');
  return [
    h('div.ws-toolbar', h('span.title-s.grow', ctx.scope ? 'Commands of this project' : 'Your commands'),
      h('button.btn.tonal#ws-cmd-new', { onclick: () => editCommand(null, ctx) }, icon('add'), 'New command')),
    h('div.ws-list#ws-cmd-list', data.mine.length
      ? data.mine.map((c) => h('div.ws-row', h('span.ws-name', usage(c)), h('span.body-s.muted.grow.ws-text', c.description),
        iconBtn('edit', `Edit /${c.name}`, () => editCommand(c, ctx), { title: 'Edit' }),
        removeBtn(`Delete /${c.name}`, { title: `Delete /${c.name}?` }, async () => { await api(`/api/workspace/commands/${c.id}`, 'DELETE'); ctx.redraw(); }, { title: 'Delete' })))
      : h('div.body-s.muted.ws-empty', 'No commands here yet. Make one for a prompt you type often.')),
    folder.length ? [h('div.title-s', 'From .astrala/commands in the working directory'),
      h('div.ws-list', folder.map((c) => h('div.ws-row', h('span.ws-name', '/' + c.name), h('span.body-s.muted.grow.ws-text', c.description || c.body.slice(0, 80)))))] : null];
}

function editCommand(c, ctx) {
  const name = h('input', { type: 'text', value: c ? c.name : '', placeholder: 'review', maxlength: 32, 'aria-label': 'Command name' });
  const desc = h('input', { type: 'text', value: c ? c.description : '', placeholder: 'Shown in the / menu', maxlength: 300, 'aria-label': 'Command description' });
  const args = h('input', { type: 'text', value: c ? c.arguments.join(', ') : '', placeholder: 'file, focus (optional)', 'aria-label': 'Argument names' });
  const body = h('textarea.mono', { rows: 8, 'aria-label': 'Template', placeholder: 'Review $file with a focus on $focus. Extra notes: $ARGUMENTS' }); body.value = c ? c.body : '';
  dialog({ title: c ? `Edit /${c.name}` : 'New command', iconName: 'terminal', size: 'wide',
    body: h('div.col.gap12', field('Name', name), field('Description', desc), field('Arguments', args),
      field('Template', body, 'Markdown. $ARGUMENTS is everything after the name; $1 … $9 are its words; declared arguments are $name (or name=value).')),
    actions: [{ label: 'Cancel', run: (x) => x.close() }, { label: 'Save', kind: 'filled', run: async (x) => {
      const out = { name: name.value.trim(), description: desc.value.trim(), arguments: args.value.split(/[,\s]+/).filter(Boolean), body: body.value };
      if (await attempt(() => (c ? api(`/api/workspace/commands/${c.id}`, 'PUT', out)
        : api('/api/workspace/commands', 'POST', { ...out, project_id: ctx.scope || undefined })))) { x.close(); ctx.redraw(); }
    } }] });
}
