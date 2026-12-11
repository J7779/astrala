// Small i18n layer: t('key', {vars}, 'default') with English fallback, lazily loaded locale JSON
// (static/locales/<code>.json), Intl formatting for numbers and dates, and RTL through <html dir>.
//
// How a page adopts it (no rewrite needed):
//   import { t, fmtNumber, fmtDate, onLanguage } from '../i18n.js';
//   h('h1', t('mypage.title', null, 'My page'))            // the third argument is the English fallback
//   onLanguage(() => rerender());                          // optional: redraw when the user switches language
//   Static markup can carry data-i18n="key" (text), data-i18n-title, data-i18n-placeholder, data-i18n-aria-label;
//   applyI18n(rootElement) fills them in. Put new keys in static/locales/en.json (and the other locales;
//   missing keys simply fall back to English). Placeholders are {name}.
// This module does not touch the DOM at import, so it also runs in node (tests).

export const LANGS = [['en', 'English'], ['es', 'Español'], ['fr', 'Français'], ['de', 'Deutsch'], ['pt', 'Português'],
  ['ja', '日本語'], ['zh-CN', '简体中文'], ['ar', 'العربية']];
const CODES = LANGS.map((l) => l[0]);

export const isRtl = (code) => /^(ar|he|fa|ur)(\b|-|$)/.test(String(code || ''));

/** The best supported language for a list of BCP 47 tags (navigator.languages); English when none fits. */
export function pickLanguage(tags) {
  for (const raw of tags || []) {
    const tag = String(raw || '');
    if (CODES.includes(tag)) return tag;
    const base = tag.split('-')[0].toLowerCase();
    if (base === 'zh') { if (/Hant|-(TW|HK|MO)\b/i.test(tag)) continue; return 'zh-CN'; }
    if (CODES.includes(base)) return base;
  }
  return 'en';
}

function fill(s, vars) {
  return vars ? String(s).replace(/\{(\w+)\}/g, (m, k) => (vars[k] != null ? String(vars[k]) : m)) : String(s);
}
/** A translator over one dictionary with a fallback dictionary (pure; used by t() and by tests). */
export function makeTranslator(dict, fallback = {}) {
  return (key, vars, def) => {
    const s = Object.prototype.hasOwnProperty.call(dict, key) ? dict[key]
      : Object.prototype.hasOwnProperty.call(fallback, key) ? fallback[key] : (def != null ? def : key);
    return fill(s, vars);
  };
}

let current = 'en';
let EN = {};
let DICT = {};
let translate = makeTranslator({}, {});
const cache = new Map();
const listeners = new Set();

async function load(code) {
  if (!cache.has(code)) {
    cache.set(code, fetch(`/static/locales/${code}.json`).then((r) => (r.ok ? r.json() : {})).catch(() => ({})));
  }
  return cache.get(code);
}

export const t = (key, vars, def) => translate(key, vars, def);
export const currentLanguage = () => current;
export const onLanguage = (fn) => { listeners.add(fn); return () => listeners.delete(fn); };
export const browserLanguage = () => pickLanguage(typeof navigator !== 'undefined' ? navigator.languages || [navigator.language] : []);

/** Switch language ('' = follow the browser). Loads the locale, sets <html lang dir>, refreshes marked-up text. */
export async function setLanguage(code) {
  const lang = code && CODES.includes(code) ? code : browserLanguage();
  EN = await load('en');
  DICT = lang === 'en' ? EN : await load(lang);
  current = lang;
  translate = makeTranslator(DICT, EN);
  if (typeof document !== 'undefined') {
    document.documentElement.lang = lang;
    document.documentElement.dir = isRtl(lang) ? 'rtl' : 'ltr';
    try { localStorage.setItem('astrala.lang', lang); } catch {}
    applyI18n(document);
  }
  for (const fn of listeners) { try { fn(lang); } catch (e) { console.error(e); } }
  return lang;
}

/** Fill data-i18n* attributes under root. The original English text is kept as the fallback. */
export function applyI18n(root) {
  for (const el of root.querySelectorAll('[data-i18n]')) {
    if (el.dataset.i18nDef == null) el.dataset.i18nDef = el.textContent;
    el.textContent = t(el.dataset.i18n, null, el.dataset.i18nDef);
  }
  for (const attr of ['title', 'placeholder', 'aria-label']) {
    const data = 'i18n' + attr.replace(/(^|-)(\w)/g, (m, d, c) => c.toUpperCase());
    for (const el of root.querySelectorAll(`[data-i18n-${attr}]`)) {
      const defKey = data + 'Def';
      if (el.dataset[defKey] == null) el.dataset[defKey] = el.getAttribute(attr) || '';
      el.setAttribute(attr, t(el.dataset[data], null, el.dataset[defKey]));
    }
  }
}

export const fmtNumber = (n, opts) => new Intl.NumberFormat(current, opts).format(n);
export const fmtDate = (d, opts = { dateStyle: 'medium', timeStyle: 'short' }) => new Intl.DateTimeFormat(current, opts).format(d instanceof Date ? d : new Date(d));
export function fmtRelative(seconds) {
  const rtf = new Intl.RelativeTimeFormat(current, { numeric: 'auto' });
  const a = Math.abs(seconds);
  for (const [unit, size] of [['year', 31536000], ['month', 2592000], ['week', 604800], ['day', 86400], ['hour', 3600], ['minute', 60]]) {
    if (a >= size) return rtf.format(Math.round(seconds / size), unit);
  }
  return rtf.format(Math.round(seconds), 'second');
}
