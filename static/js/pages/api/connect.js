// API → Connect: copy-paste setup for OpenAI, Anthropic (incl. Claude Code) and Ollama-style clients. Advanced mode
// lists every snippet; Simple mode shows one, chosen by the kind of tool.

import { h, icon, put, copyText, defaultModel, refreshModels, S } from '../../core.js';
import { toast, select } from '../../ui.js';
import { isServer } from './shared.js';

/** Every snippet uses this server's address and a model it really has (its default), so it runs as copied. */
function snippets() {
  const o = location.origin;
  const key = isServer() ? 'ak_your_key' : 'not-needed';
  const model = defaultModel() || 'your-model-id';
  return [
    { id: 'openai', title: 'OpenAI SDK (Python)', sub: 'Chat Completions and the Responses API.',
      text: `from openai import OpenAI\nclient = OpenAI(base_url="${o}/v1", api_key="${key}")\nr = client.chat.completions.create(model="${model}", messages=[{"role": "user", "content": "Hello"}])\nprint(r.choices[0].message.content)` },
    { id: 'anthropic', title: 'Anthropic SDK (Python)', sub: 'Messages API at /v1/messages, incl. streaming, tools and thinking. count_tokens is an estimate (about 4 characters per token).',
      text: `import anthropic\nclient = anthropic.Anthropic(base_url="${o}", api_key="${key}")\nm = client.messages.create(model="${model}", max_tokens=1024, messages=[{"role": "user", "content": "Hello"}])\nprint(m.content[0].text)` },
    { id: 'claude-code', title: 'Claude Code', sub: 'Model names Claude Code asks for map to your aliases, or the default model.',
      text: `export ANTHROPIC_BASE_URL="${o}"\nexport ANTHROPIC_AUTH_TOKEN="${key}"\nclaude` },
    { id: 'ollama', title: 'Ollama-style clients', sub: 'Use the /ollama prefix as the host (Open WebUI, ollama-python, editors with Ollama support).',
      text: `from ollama import Client\nclient = Client(host="${o}/ollama"${isServer() ? `, headers={"Authorization": "Bearer ${key}"}` : ''})\nprint(client.chat(model="${model}", messages=[{"role": "user", "content": "Hello"}]).message.content)\n\n# curl\ncurl ${o}/ollama/api/tags${isServer() ? ` -H "Authorization: Bearer ${key}"` : ''}` },
    { id: 'curl', title: 'curl (OpenAI format)', sub: null,
      text: `curl ${o}/v1/chat/completions -H "Content-Type: application/json"${isServer() ? ` -H "Authorization: Bearer ${key}"` : ''} \\\n  -d '{"model": "${model}", "messages": [{"role": "user", "content": "Hello"}]}'` },
  ];
}

const copyBtn = (s) => h('button.btn.text', { 'aria-label': `Copy: ${s.title}`, onclick: async () => toast((await copyText(s.text)) ? 'Copied' : 'Copy failed') }, icon('content_copy'), 'Copy');
const code = (s) => h('pre.api-code', { tabindex: 0, 'aria-label': s.title }, s.text);
// The snippets name the default model, which is known once the model list has been read.
const modelsReady = async () => { if (!S.models.length) { try { await refreshModels(); } catch {} } };

export async function renderConnect(pane) {
  await modelsReady();
  put(pane,
    h('p.body-m.muted', isServer() ? 'Replace ak_your_key with a key from the Keys tab.' : 'Local mode: no key is needed from this computer (clients that insist on one can send any text, or a key from the Keys tab to get its limits and usage line).'),
    snippets().map((s) => h('section.card.outlined.api-section',
      h('div.row.gap8', h('div.grow', h('div.title-s', s.title), s.sub ? h('div.body-s.muted', s.sub) : null), copyBtn(s)), code(s))));
}

let chosen = 'openai';
/** Simple mode: one snippet, for the kind of tool that is picked. */
export async function renderConnectOne(pane) {
  await modelsReady();
  const all = snippets();
  const card = h('section.card.outlined.api-section');
  const draw = () => {
    const s = all.find((x) => x.id === chosen);
    card.textContent = '';
    const kind = select(all.map((x) => ({ value: x.id, label: x.title })), chosen, (v) => { chosen = v; draw(); card.querySelector('select').focus(); }, 'input.dense');
    kind.setAttribute('aria-label', 'Kind of tool');
    put(card, h('div.row.gap8.wrap', h('h2.title-m.grow', 'Connect a tool'), kind, copyBtn(s)),
      h('p.body-s.muted', isServer() ? 'Replace ak_your_key with one of your keys.' : 'No key is needed on this computer; tools that insist on one accept any text.'), code(s));
  };
  draw();
  put(pane, card);
}
