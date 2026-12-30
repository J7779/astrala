// Markdown rendering. Small, dependency-free, and safe: everything is escaped before any
// tag is produced. StreamRenderer keeps streaming cheap by re-rendering only the last block.

import { esc } from './core.js';

function inline(s, opts) {
  // Every tag this function produces is stashed behind a placeholder at once, so a later rule can never
  // match inside markup an earlier rule made (that is how attacker-named attributes used to appear).
  const kept = [];
  const keep = (html) => { kept.push(html); return `\u0000${kept.length - 1}\u0000`; };
  const plain = (t) => t.replace(/\u0000\d*\u0000?/g, '');
  s = s.replace(/\u0000/g, '');
  s = s.replace(/`([^`\n]+)`/g, (_, c) => keep(`<code>${esc(c)}</code>`));
  s = esc(s);
  s = s.replace(/!\[([^\]]*)\]\((https?:\/\/[^\s)]+|data:image\/[^\s)]+)\)/g, (_, alt, src) => keep(`<img alt="${plain(alt)}" src="${plain(src)}" loading="lazy">`));
  s = s.replace(/\[([^\]]+)\]\((https?:\/\/[^\s)]+)\)/g, (_, text, href) => keep(`<a href="${plain(href)}" target="_blank" rel="noopener noreferrer">`) + text + keep('</a>'));
  s = s.replace(/(^|[\s(])(https?:\/\/[^\s<)\u0000]+[^\s<).,;:!?\u0000])/g, (_, pre, url) => pre + keep(`<a href="${url}" target="_blank" rel="noopener noreferrer">${url}</a>`));
  s = s.replace(/\*\*([^*]+)\*\*/g, '<strong>$1</strong>');
  s = s.replace(/(^|[^*\w])\*([^*\s][^*]*)\*/g, '$1<em>$2</em>');
  s = s.replace(/(^|[^_\w])_([^_\s][^_]*)_(?![\w])/g, '$1<em>$2</em>');
  s = s.replace(/~~([^~]+)~~/g, '<del>$1</del>');
  if (opts && opts.cite) s = s.replace(/\[(\d{1,2})\](?!\()/g, (m, n) => (opts.cite(+n) ? keep(`<button class="cite" data-cite="${n}" title="${esc(opts.cite(+n))}">${n}</button>`) : m));
  return s.replace(/\u0000(\d+)\u0000/g, (_, n) => kept[n] || '');
}

const LIST_RE = /^(\s*)([-*+]|\d+[.)])\s+(.*)$/;

function parseList(lines, i, opts) {
  const base = lines[i].match(LIST_RE)[1].length;
  const tag = /^\s*\d/.test(lines[i]) ? 'ol' : 'ul';
  const items = [];
  while (i < lines.length) {
    const m = lines[i].match(LIST_RE);
    if (!m) {
      if (/^\s*$/.test(lines[i]) && i + 1 < lines.length) {
        const next = lines[i + 1].match(LIST_RE);
        if (next && next[1].length >= base) { i++; continue; }
      }
      break;
    }
    if (m[1].length < base) break;
    if (m[1].length > base + 1 && items.length) {
      const [html, ni] = parseList(lines, i, opts);
      items[items.length - 1] += html;
      i = ni;
      continue;
    }
    const task = m[3].match(/^\[( |x|X)\]\s+(.*)$/);
    items.push(task ? `<span class="task ${task[1] === ' ' ? '' : 'done'}" role="img" aria-label="${task[1] === ' ' ? 'To do' : 'Done'}"></span>${inline(task[2], opts)}` : inline(m[3], opts));
    i++;
    while (i < lines.length && /^\s+\S/.test(lines[i]) && !LIST_RE.test(lines[i]) && !/^\s*```/.test(lines[i])) {
      items[items.length - 1] += ' ' + inline(lines[i].trim(), opts);
      i++;
    }
  }
  return [`<${tag}>${items.map((x) => `<li>${x}</li>`).join('')}</${tag}>`, i];
}

// ---- a tiny highlighter: comments, strings, numbers, keywords. Good enough to scan code.
const KEYWORDS = new Set(('if else elif for while return def class import from as in is not and or try except finally with lambda yield pass break continue raise ' +
  'function const let var new async await export default switch case throw catch typeof instanceof this super extends static public private protected void ' +
  'int float double bool boolean char string struct enum interface type impl fn use mod pub mut match loop go func package defer select chan map range ' +
  'true false null nil None True False undefined self echo then fi do done esac local SELECT FROM WHERE INSERT UPDATE DELETE JOIN ON GROUP BY ORDER LIMIT CREATE TABLE').split(' '));
function highlight(code, lang) {
  if (code.length > 40000 || /^(text|txt|plain|output|console|log|diff|)$/.test(lang || '')) return lang === 'diff' ? highlightDiff(code) : esc(code);
  const hash = /^(py|python|sh|bash|zsh|shell|rb|ruby|yaml|yml|toml|ini|r|perl|make|dockerfile)$/.test(lang);
  const sql = /^sql$/.test(lang);
  const re = new RegExp([
    hash ? '(#[^\\n]*)' : sql ? '(--[^\\n]*)' : '(\\/\\/[^\\n]*|\\/\\*[\\s\\S]*?\\*\\/)',
    '("""[\\s\\S]*?"""|\'\'\'[\\s\\S]*?\'\'\'|"(?:\\\\.|[^"\\\\\\n])*"|\'(?:\\\\.|[^\'\\\\\\n])*\'|`(?:\\\\.|[^`\\\\])*`)',
    '(\\b\\d[\\d_]*(?:\\.\\d+)?(?:[eE][+-]?\\d+)?\\b)',
    '(\\b[A-Za-z_][A-Za-z0-9_]*\\b)',
  ].join('|'), 'g');
  let out = ''; let last = 0; let m;
  while ((m = re.exec(code))) {
    out += esc(code.slice(last, m.index));
    last = re.lastIndex;
    if (m[1]) out += `<span class="tk-c">${esc(m[1])}</span>`;
    else if (m[2]) out += `<span class="tk-s">${esc(m[2])}</span>`;
    else if (m[3]) out += `<span class="tk-n">${esc(m[3])}</span>`;
    else if (KEYWORDS.has(m[4])) out += `<span class="tk-k">${esc(m[4])}</span>`;
    else if (code[last] === '(') out += `<span class="tk-f">${esc(m[4])}</span>`;
    else out += esc(m[4]);
  }
  return out + esc(code.slice(last));
}
export function highlightDiff(code) {
  // Every line is its own block element, so lines are joined without newlines.
  return code.split('\n').map((l) => {
    const cls = l.startsWith('+++') || l.startsWith('---') ? 'df-h' : l.startsWith('@@') ? 'df-hunk' : l.startsWith('+') ? 'df-a' : l.startsWith('-') ? 'df-d' : 'df-n';
    return `<span class="${cls}">${esc(l) || ' '}</span>`;
  }).join('');
}

function codeBlock(lang, body, done) {
  const code = done ? highlight(body, (lang || '').toLowerCase()) : esc(body);
  return `<pre class="code"><div class="code-head"><span>${esc(lang || 'text')}</span><button type="button" data-copy title="Copy code"><span class="ms s16" aria-hidden="true">content_copy</span>Copy</button></div><code>${code}</code></pre>`;
}

export function md(src, opts = {}) {
  const lines = String(src || '').replace(/\r/g, '').split('\n');
  const out = [];
  let i = 0;
  const cells = (row) => row.trim().replace(/^\||\|$/g, '').split('|').map((c) => c.trim());
  const isBlockStart = (l) => /^\s*```/.test(l) || /^#{1,6}\s/.test(l) || /^\s*>/.test(l) || LIST_RE.test(l);
  while (i < lines.length) {
    const line = lines[i];
    let m;
    if ((m = line.match(/^\s*```\s*([\w+#.-]*)/))) {
      const buf = [];
      i++;
      while (i < lines.length && !/^\s*```\s*$/.test(lines[i])) buf.push(lines[i++]);
      const closed = i < lines.length;
      i++;
      out.push(codeBlock(m[1], buf.join('\n'), closed || !opts.streaming));
    } else if (/^\s*$/.test(line)) {
      i++;
    } else if ((m = line.match(/^(#{1,6})\s+(.*)$/))) {
      out.push(`<h${m[1].length}>${inline(m[2], opts)}</h${m[1].length}>`);
      i++;
    } else if (/^\s*([-*_])(\s*\1){2,}\s*$/.test(line)) {
      out.push('<hr>');
      i++;
    } else if (/^\s*>/.test(line)) {
      const buf = [];
      while (i < lines.length && /^\s*>/.test(lines[i])) buf.push(lines[i++].replace(/^\s*>\s?/, ''));
      out.push(`<blockquote>${md(buf.join('\n'), opts)}</blockquote>`);
    } else if (line.includes('|') && i + 1 < lines.length && /^\s*\|?\s*:?-{2,}:?\s*(\|\s*:?-{2,}:?\s*)*\|?\s*$/.test(lines[i + 1])) {
      const head = cells(line);
      i += 2;
      const rows = [];
      while (i < lines.length && lines[i].includes('|') && !/^\s*$/.test(lines[i])) rows.push(cells(lines[i++]));
      out.push(`<div class="table-wrap"><table class="table"><thead><tr>${head.map((c) => `<th scope="col">${inline(c, opts)}</th>`).join('')}</tr></thead><tbody>${rows.map((r) => `<tr>${r.map((c) => `<td>${inline(c, opts)}</td>`).join('')}</tr>`).join('')}</tbody></table></div>`);
    } else if (LIST_RE.test(line)) {
      const [html, ni] = parseList(lines, i, opts);
      out.push(html);
      i = ni;
    } else {
      const buf = [];
      while (i < lines.length && !/^\s*$/.test(lines[i]) && !(buf.length && isBlockStart(lines[i]))) buf.push(lines[i++]);
      out.push(`<p>${buf.map((l) => inline(l, opts)).join('<br>')}</p>`);
    }
  }
  return out.join('');
}

/** Where the source can be cut so that everything before it is finished blocks: the last blank
 *  line that is outside a code fence and not inside a list or table that may still grow. */
function stableCut(src) {
  let fence = false; let cut = 0; let pos = 0;
  const lines = src.split('\n');
  for (let i = 0; i < lines.length - 1; i++) {
    const l = lines[i];
    if (/^\s*```/.test(l)) fence = !fence;
    pos += l.length + 1;
    if (!fence && /^\s*$/.test(l)) {
      const next = lines[i + 1] || '';
      if (!LIST_RE.test(next) && !/^\s+\S/.test(next) && !next.includes('|')) cut = pos;
    }
  }
  return cut;
}

/** Renders growing Markdown into `root` without redoing finished blocks. */
export class StreamRenderer {
  constructor(root, opts = {}) {
    this.root = root; this.opts = opts; this.done = 0;
    this.stable = document.createElement('div'); this.tail = document.createElement('div');
    this.stable.className = 'md-stable'; this.tail.className = 'md-tail';
    root.textContent = ''; root.append(this.stable, this.tail);
  }
  update(src, final = false) {
    const cut = final ? src.length : stableCut(src);
    if (cut > this.done) {
      this.stable.insertAdjacentHTML('beforeend', md(src.slice(this.done, cut), this.opts));
      this.done = cut;
    }
    this.tail.innerHTML = final ? '' : md(src.slice(this.done), { ...this.opts, streaming: true });
  }
}
