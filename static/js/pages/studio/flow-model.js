// Flow model: the node types, how nodes connect, and new nodes and flows. Pure data, no DOM; flows.js edits it,
// flow-canvas.js and flow-forms.js show it.

import { uid } from '../../core.js';

export const TYPES = {
  message: { label: 'Message', icon: 'chat', hint: 'Say something to the user' },
  question: { label: 'Question', icon: 'help', hint: 'Ask, check the answer, store it in a variable' },
  condition: { label: 'Condition', icon: 'route', hint: 'Branch on an expression' },
  set: { label: 'Set variable', icon: 'code', hint: 'Compute a value' },
  tool: { label: 'Tool call', icon: 'build', hint: 'Call a tool this agent may use' },
  generate: { label: 'Generative answer', icon: 'auto_awesome', hint: 'Let the model answer with instructions' },
  goto_flow: { label: 'Go to flow', icon: 'subdirectory_arrow_right', hint: 'Hand off to another flow' },
  goto_agent: { label: 'Hand off to agent', icon: 'support_agent', hint: 'Another agent continues the conversation' },
  end: { label: 'End', icon: 'stop_circle', hint: 'End the flow or the conversation' },
};
export const ENTITIES = [['text', 'Text'], ['number', 'Number'], ['yesno', 'Yes / no'], ['choice', 'Choice'], ['date', 'Date'], ['email', 'Email'], ['regex', 'Pattern']];
export const SYSTEM = [['', 'Topic (triggered)'], ['greeting', 'Conversation start'], ['fallback', 'Fallback (nothing matched)'], ['escalate', 'Escalate'], ['error', 'On error']];
export const NODE_W = 210; export const HEAD = 30; export const BODY = 38; export const PORT = 22;   // px, as in flows.css

export const edgesOf = (n) => {
  switch (n.type) {
    case 'message': case 'set': case 'generate': return [['next', 'Next']];
    case 'question': return [['next', 'Answered'], ['fail_next', 'Gave up']];
    case 'tool': return [['next', 'Next'], ['error_next', 'On error']];
    case 'condition': return [...(n.branches || []).map((b, i) => [`b${i}`, `If ${b.expr || '…'}`]), ['else_next', 'Else']];
    default: return [];
  }
};
export const getEdge = (n, key) => (key.startsWith('b') && n.type === 'condition' && /^b\d+$/.test(key) ? (n.branches[+key.slice(1)] || {}).next : n[key]) || '';
export const setEdge = (n, key, v) => { if (n.type === 'condition' && /^b\d+$/.test(key)) n.branches[+key.slice(1)].next = v; else n[key] = v; };
export const summary = (n) => {
  switch (n.type) {
    case 'message': case 'end': return n.text || (n.type === 'end' ? (n.scope === 'conversation' ? 'End conversation' : 'End flow') : '');
    case 'question': return `${n.text || ''} → ${n.var || '?'} (${n.entity})`;
    case 'condition': return `${(n.branches || []).length} branch(es) + else`;
    case 'set': return `${n.var || '?'} = ${n.expr || ''}`;
    case 'tool': return `${n.tool || '?'}${n.var ? ' → ' + n.var : ''}`;
    case 'generate': return n.instructions || 'Model answers';
    case 'goto_flow': return `→ ${n.flow || '?'}`;
    case 'goto_agent': return `→ agent ${n.agent || '?'}`;
    default: return '';
  }
};
export const nodeHeight = (n) => HEAD + BODY + Math.max(edgesOf(n).length, 0) * PORT + 6;
export const newNode = (type, x, y) => {
  const n = { id: 'n' + uid().slice(-7), type, x: Math.round(x), y: Math.round(y) };
  if (type === 'message') Object.assign(n, { text: 'Hello!', next: '' });
  if (type === 'question') Object.assign(n, { text: 'What is your name?', var: 'answer', entity: 'text', options: [], pattern: '', retry_text: '', max_retries: 2, skip_if_known: false, next: '', fail_next: '' });
  if (type === 'condition') Object.assign(n, { branches: [{ expr: 'answer == "yes"', next: '' }], else_next: '' });
  if (type === 'set') Object.assign(n, { var: 'value', expr: '1', next: '' });
  if (type === 'tool') Object.assign(n, { tool: '', args: {}, var: 'result', next: '', error_next: '' });
  if (type === 'generate') Object.assign(n, { instructions: '', knowledge: false, var: '', next: '' });
  if (type === 'goto_flow') Object.assign(n, { flow: '' });
  if (type === 'goto_agent') Object.assign(n, { agent: '', text: '' });
  if (type === 'end') Object.assign(n, { scope: 'flow', text: '' });
  return n;
};

/** A new flow, ready to edit. `make(node)` returns its nodes in order, each connected to the next one; without it the
 *  flow says hello and ends. */
export function newFlow(name = 'New flow', make = null, extra = {}) {
  const nodes = make ? make() : [newNode('message', 60, 60), newNode('end', 360, 60)];
  nodes.forEach((n, i) => { if (nodes[i + 1] && 'next' in n && !n.next) n.next = nodes[i + 1].id; });
  return { id: 'f' + uid().slice(-9), name, description: '', enabled: true, system: '',
    trigger: { phrases: [], regex: '', intent: false, threshold: 0.6 }, start: nodes[0].id, variables: [], nodes, ...extra };
}
const at = (type, i, fields) => Object.assign(newNode(type, 60 + i * 270, 60), fields);

/** First-run examples: small, valid flows somebody can change. */
export const STARTERS = [
  { id: 'ask', icon: 'help', label: 'Ask a question', hint: 'Ask for a name and use the answer',
    make: () => newFlow('Ask for a name', () => [at('question', 0, { text: 'What is your name?', var: 'name', entity: 'text' }), at('message', 1, { text: 'Nice to meet you, {name}!' }), at('end', 2)],
      { trigger: { phrases: ['sign me up'], regex: '', intent: false, threshold: 0.6 } }) },
  { id: 'greet', icon: 'chat', label: 'Greet people', hint: 'Say something when a conversation starts',
    make: () => newFlow('Greeting', () => [at('message', 0, { text: 'Hello! How can I help?' }), at('end', 1)], { system: 'greeting' }) },
  { id: 'blank', icon: 'add', label: 'Blank flow', hint: 'Start from a message and an end', make: () => newFlow() },
];

/** The nodes in reading order: from the start along the connections, then the ones nothing leads to. */
export function readingOrder(f) {
  const order = []; const seen = new Set(); const byId = new Map(f.nodes.map((n) => [n.id, n]));
  const walk = (id) => { const n = byId.get(id); if (!n || seen.has(id)) return; seen.add(id); order.push(n); for (const [k] of edgesOf(n)) walk(getEdge(n, k)); };
  walk(f.start); f.nodes.forEach((n) => walk(n.id));
  return order;
}
