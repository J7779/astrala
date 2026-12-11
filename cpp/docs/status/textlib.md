# WP-03 textlib — status

Library `astrala_textlib` (namespace `astrala::textlib`), depends on `base` only (`result.hpp`, `json.hpp`,
`text.hpp`, `encoding.hpp`; `base` built and linked normally). No routes, no tables, no threads of its own.

## Public API (cpp/include/astrala/textlib/)

### regex.hpp — linear-time regular expressions, Python `re` syntax and semantics
- `Regex::compile(pattern, RegexOptions{flags, allow_char_lookaround})` → `Result<Regex>`. Flags have Python's values:
  `kIgnoreCase`=2, `kMultiline`=8, `kDotAll`=16, `kVerbose`=64, `kAscii`=256.
- `search / match / fullmatch(text, pos=0, endpos=npos, MatchLimits{step_budget})` → `Result<std::optional<Match>>`
  (pos/endpos as Python: `^`/`\A` only at the real start, `\b` and look-behind see text before pos, endpos truncates).
- `contains(text)` → `Result<bool>`; `for_each(text, fn)` (finditer, fn returns false to stop);
  `find_all(text, max_matches)`; `sub(template | function, text, count)`; `split(text, maxsplit)` →
  `vector<optional<string>>` (nullopt = group that did not take part); `groups()`, `group_index(name)`, `pattern()`,
  `program_size()`.
- `Match`: `groups()`, `matched(i)`, `group(i | name)`, `start(i)`, `end(i)`, `group_index(name)`, `subject()`.
  Positions are BYTE offsets into the UTF-8 subject; `char_offset(text, byte)` gives Python's code-point index.
- `regex_escape(text)` (re.escape), `char_offset(text, byte)`,
  `regex_problem(pattern)` — port of `astrala/studio.py regex_problem` (same checks, same order, same texts; the
  checks themselves run on this engine).
- Errors: `regex_syntax` (Python refuses too; Python's exact message incl. "at position N" and "(line L, column C)"),
  `regex_unsupported` (valid Python, refused here), `regex_limit` (too large), `limit` (step budget exhausted at match
  time; status 503).
- A `Regex` is immutable; copies share the program; concurrent use from several threads is safe (TSan run below).

Supported syntax: literals; escapes `\a \b(in class) \f \n \r \t \v \\ \0 \ooo \xhh \uhhhh \Uhhhhhhhh` and escaped
punctuation; `.`; `\d \D \w \W \s \S` (Unicode as Python str patterns — `\w` = `isalnum()` or `_`, `\d` = `isdecimal()`,
`\s` = `isspace()`; ASCII with `a`); classes `[...]`, `[^...]`, ranges, class escapes, `]` first literal; anchors
`^ $ \A \Z \b \B` (Python 3.14: `\B` matches the empty string, `\b` does not); groups `( )`, `(?: )`, `(?P<name> )`,
`(?#comment)`; alternation; repeats `* + ? {m} {m,} {,n} {m,n}` greedy and lazy (`{` that is not a repeat is a literal,
as Python); inline flags `(?aimsux)` at the start (Python 3.11+ rule: elsewhere is an error), scoped
`(?imsx-imsx:...)`, `(?a:...)`; VERBOSE whitespace/comments; IGNORECASE exactly as `_sre` (simple lower-case mapping,
`unicode_iscased`, `re._casefix` extra cases; ASCII rules with `a`). Unicode data: `unicode_tables.inc`, generated
from Python 3.14.10 (Unicode 16.0.0) by `cpp/src/textlib/gen_unicode_tables.py` (data only).
Invalid UTF-8 in the subject: each bad byte is one character U+DC80..U+DCFF (Python's surrogateescape), so `.` and
negated classes match it and nothing crashes. A pattern must be valid UTF-8.

Refused (`regex_unsupported`, message "... is not supported at position N"): back-references `\1` `(?P=name)`;
look-ahead/look-behind `(?=) (?!) (?<=) (?<!)` — except, with `allow_char_lookaround`, a look-around whose body is
exactly one character test (literal, class, `.`, escape class): this is what guardrails.py's built-in PII detectors
use (`(?<![\w.+-])`, `(?![\w-])`, ...); conditionals `(?(1)..)`; atomic groups `(?>..)`; possessive repeats
`*+ ++ ?+ {m,n}+`; `\N{name}`. Python's own syntax checks still run first for these (e.g. `(?<=a+)b` gives Python's
"look-behind requires fixed-width pattern", `\2` without a group gives "invalid group reference 2 at position 1").
`regex_problem()` returns Python's texts for every pattern Python refuses or that Python's checks refuse; for the
few patterns Python accepts but this engine cannot run (atomic, possessive, `\N{}`, size limit) it returns
"This pattern uses a feature that is not supported: <reason>" (Python returns None there).

Engine: Pike VM; each program counter at most once per text position; time O(text × program), memory
O(program × slots), no recursion on the subject (closure uses an explicit stack). Python's rule "a repeat stops after
an iteration that matched empty, keeping that iteration" is reproduced with per-repeat registers; unbounded repeats
of a body that can match empty alternate between two copies of the body so the empty iteration is not cut by
deduplication (this doubles the program per nesting level of such repeats; bounded by the program limit).
A first-byte filter skips positions that cannot start a match.

Limits (named constants in regex.hpp): pattern 64 KiB; program 100 000 instructions after expanding counted repeats
(`a{100000}` is refused, `\d{1,40000}` accepted); 500 groups; nesting 250; VM cells (program × slots) 2^21;
step budget per call 2 000 000 000 (`MatchLimits`, the deadline); `sub` result 256 MiB; `find_all` 1 000 000 matches.
Python's own limits are kept where they are errors in Python (MAXREPEAT → "the repetition number is too large").

Measured (Release, Apple M-series, `bench` in the session scratchpad, single thread):

| pattern | text | time |
|---|---|---|
| `(a+)+$` | 1 MB of `a` + `!` | 54 ms |
| `(a\|aa)+$` | 1 MB | 73 ms |
| `(a*)*b` | 1 MB | 110 ms |
| `(.*a){20}` | 100 KB | 98 ms |
| `\d{1,40000}x` (80 003 instructions) | 3 000 digits | 68 ms |
| `def \w+\(` finditer | 1 MB source, 20 000 matches | 15 ms |
| `\b\w+\b` finditer | 1 MB, 160 000 matches | 39 ms |
| `TODO\|FIXME` | 1 MB | 1.8 ms |
| guardrails-style email pattern (1 319 instructions) | 1 MB | 67 ms |

The catastrophic-pattern test (8 patterns on 30 B–100 KB) runs in ≤ 25 ms each in Debug, ≤ 250 ms under ASan.
Python needed more than 0.5 s for 22 of the generated fixture cases (kept in `regex_python_slow.json`); every one
runs here in a few ms.

### template.hpp — page templates (Jinja subset)
- `Templates::load_directory(dir, TemplateOptions)`, `Templates::from_sources({name, source}...)`,
  `render(name, Json context)` → `Result<std::string>`, `contains(name)`, `html_escape(text)` (markupsafe).
- Environment of `astrala/web.py`: autoescape, StrictUndefined, trim_blocks, lstrip_blocks, no trailing newline
  (options can switch each). Supported: `{{ }}`, `{# #}`, `-`/`+` whitespace control, `if/elif/else`,
  `for ... in ... / else` with `loop.*`, `block`/`endblock [name]`, `extends` (multi-level, most-derived block wins),
  `include` (current scope), names, literals, `a.b`, `a['b']`, `a[0]`, `a.0`, filters `urlencode` (string: quote with
  safe "/"; dict/pairs: query string with `+`), `tojson` (htmlsafe_json_dumps, sort_keys, `<` etc.), `e`/`escape`,
  `safe`, `length`/`count`, `default`/`d`; tests `defined`, `undefined`, `none` (and `is not`); `not`, `and`/`or`
  (return operands), `== != < <= > >=`, `in`, `not in`, `x if c else y`; values print as Python `str()` (True, None,
  `[1, 'two']`, floats as repr).
- Errors: `template_syntax` ("<file> line N: <Jinja-like message>"), `template_undefined` (Jinja's text:
  "'x' is undefined", "'dict object' has no attribute 'x'"), `template_error`, `not_found` ("TemplateNotFound: x"),
  `limit`. Not supported (parse error naming the tag): `set`, `macro`, `call`, `import`, `raw`, `with`, `filter`
  blocks, `super()`, arithmetic, tuple unpacking in `for`.
- Limits: 1 MiB per template, 256 templates, nesting 64 (statements and expressions), include/extends depth 16
  (cycles end with `limit`), output 16 MiB.

### diff.hpp — difflib
`SequenceMatcher(a, b, autojunk=true)` over line views: `matching_blocks()`, `opcodes()`, `grouped_opcodes(n)`,
`find_longest_match(...)`; `unified_diff(a, b, fromfile, tofile, fromfiledate, tofiledate, n=3, lineterm="\n")`;
`split_lines(text, keepends, bytes_mode)` (str.splitlines / bytes.splitlines); `diff_tag_name()`. Same algorithm as
difflib (isjunk=None, popular-element heuristic), so O(n·m) worst case like Python: callers keep devtools.py's
REVIEW_MAX_LINES cap.

### glob.hpp — fnmatch and pathlib glob
`FnPattern::compile(pattern)` / `match(name)`, `fnmatchcase(name, pattern)`, `fnmatch(name, pattern)` (POSIX: same),
`glob(base, pattern, fn)` (pathlib.Path.glob: `**` whole segment = zero or more directories without following
symlinked directories, trailing `/` = directories only, ending in `**` also yields files and the base itself,
wildcards match hidden names, case-sensitive, duplicate results of several `**` removed; errors for empty/absolute
patterns as pathlib). Limits: pattern 4 KiB, `**` depth 256. fnmatch translates exactly as Python 3.14's
`fnmatch._translate` (sets, `!`, `]` first, empty/reversed ranges, set-operation escapes) onto the regex engine.

### shlex.hpp
`shlex_split(s, comments=false)` (posix, whitespace_split; errors "No closing quotation" / "No escaped character"),
`shlex_quote(s)`, `shlex_join(words)`. Limit 1 MiB input.

## Which Python it matches
regex: `re` (3.14.10) parser, compiler (IGNORECASE), `_sre` semantics; `astrala/studio.py regex_problem`;
`astrala/guardrails.py` patterns (DEADLINE → step budget; detectors via `allow_char_lookaround`);
`astrala/access.py` + 28 `astrala/features/*.py` POLICY patterns. templates: `astrala/web.py` environment, the 7
`astrala/templates/*.html`. diff: `difflib` as used by `astrala/tools.py make_diff` and `astrala/devtools.py`.
fnmatch/glob: `astrala/tools.py` (glob, grep name filter), `astrala/rules.py`, `astrala/devtools.py`. shlex:
`astrala/terminal.py`, `workspace.py`, `dataops.py`, `features/devtools.py` (rules.py uses fnmatch, not shlex).
The Python files were snapshotted at start and diffed before this report: unchanged.

## Tests (cpp/tests/textlib/, one ctest entry `textlib`, 25 test cases)
Fixtures in `cpp/tests/textlib/fixtures/` were generated once with `.venv/bin/python -I cpp/tests/textlib/gen_fixtures.py`
(deterministic seeds; the generator reads the Python tree with `ast`, imports nothing of the app; regenerate after
POLICY changes). Positions in fixtures are code points and are converted.
- `regex_cases.json`: 3 933 patterns (hand-written syntax coverage; 65 patterns Python refuses, compared by exact error message;
  14 refused patterns, 10 look-around patterns, 2 500 random patterns of the supported grammar under 9 flag sets,
  1 200 random nullable-repeat-heavy patterns) × 29 937 texts; per text search, match, fullmatch, search(pos,endpos),
  finditer spans, sub with a group template, split. **0 mismatches.** One pattern is compared on group 0 only (see
  divergences).
- `policy_corpus.json`: all 100 POLICY patterns of access.py + 28 feature modules × 725 paths (sampled from the
  patterns and mutated): same hits as Python.
- `regex_problem.json`: 224 patterns, same text as studio.regex_problem.
- `regex_python_slow.json`: the 22 generated cases where Python's backtracking exceeded 0.5 s: < 2 s total here.
- `templates.json`: the 7 page templates rendered with 2–6 contexts each (HTML specials, Unicode, providers, modes,
  embed) plus 15 synthetic templates (elif, for/else/loop, whitespace control incl. `-`/`+`, comments, CRLF,
  filters, comparisons, values, 3-level extends, include in a loop, StrictUndefined errors): 56 cases, byte-identical
  to Jinja 3.1.6 output and error texts.
- `diff.json` (34 pairs incl. ≥ 200-line inputs with popular lines and a real file): opcodes, grouped opcodes,
  autojunk opcodes, unified_diff with and without lineterm/dates; splitlines in both modes.
- `fnmatch.json` (1 660 name/pattern pairs), `shlex.json` (654 split cases incl. errors, comments; quote),
  `glob.json` (28 patterns on a tree with hidden files, a symlinked directory, spaces and brackets; recreated by the
  test under `.test-data/cpp-textlib/globtree-<pid>` and removed).
- Hand-written: regex semantics, groups/names, pos/endpos, sub/split/finditer and template errors, refusals and
  limits (deep nesting 400, 600 groups, huge repeats, 64 KiB+1 pattern, invalid UTF-8 pattern), invalid UTF-8
  subjects, 8 catastrophic patterns on up to 100 KB with a time bound, step budget, template syntax errors / include
  cycles / output limit / non-strict mode, thread-safety test.
- Mutation loops (fixed seeds): regex compiler + all matchers, 6 000 mutated patterns (2 805 compiled, 3 195
  refused) on mutated texts incl. invalid UTF-8; templates, 3 000 mutated template sets (1 008 parsed and rendered).

| configuration | build | test cases | result |
|---|---|---|---|
| Debug `cpp/build-wp03` | 0 warnings | 25 | all pass (1.2 s) |
| ASan+UBSan `cpp/build-wp03-asan` | 0 warnings | 25 | all pass, no reports (5.8 s) |
| Release `cpp/build-wp03-rel` | 0 warnings | 25 | all pass (1.2 s) |
| TSan `cpp/build-wp03-tsan` (once) | 0 warnings | thread-safety test | pass, no reports |

## Known divergences from Python (by design or documented)
1. Refused constructs listed above (back-references, general look-around, conditionals, atomic, possessive,
   `\N{}`), and patterns larger than the program limit after expanding repeats (Python accepts `a{100000}`).
   `astrala/tools.py grep_files` passes model-supplied patterns to `re` unchecked today; with this engine such
   patterns get an error instead of results (lead/WP-13 decision how to word it).
2. Captures only: in a pattern with a nullable repeat nested inside an alternation inside another repeat,
   `_sre`'s mark save/restore can leave a subgroup unset where this engine keeps an empty capture (seen in 1 of
   3 933 corpus patterns, `((\Bı?)*|(k{1,3}?))+`, 3 texts); the match span (group 0) agrees.
3. `regex_problem` for the Python-accepted-but-unsupported patterns (see above).
4. Templates: dict attribute access returns the member even for names of dict methods (`x.items`) — Jinja would
   return the method; none of the 7 templates does this.

## Files created
- `cpp/include/astrala/textlib/{regex,template,diff,glob,shlex}.hpp`
- `cpp/src/textlib/{CMakeLists.txt,regex.cpp,template.cpp,diff.cpp,glob.cpp,shlex.cpp,unicode_tables.inc,gen_unicode_tables.py}`
- `cpp/tests/textlib/{main.cpp,regex_test.cpp,regex_fixture_test.cpp,template_test.cpp,tools_test.cpp,gen_fixtures.py}`
- `cpp/tests/textlib/fixtures/{regex_cases,regex_python_slow,regex_problem,policy_corpus,templates,diff,fnmatch,shlex,glob}.json`
  (regex_cases.json is 4.2 MB)
- `cpp/docs/status/textlib.md`

## Notes for users of the library (WP-01, WP-06, WP-13, WP-14)
- Positions are bytes; Python reports code points (e.g. guardrails `detect_pii` start/end): convert with
  `char_offset()`.
- studio/guardrails searches run with `kIgnoreCase` (`_rx.I`); their 0.05 s `regex` timeout maps to
  `MatchLimits::step_budget` (a timeout in Python returns "no match": treat `limit` the same way there).
- The built-in PII detectors need `RegexOptions{.allow_char_lookaround = true}`; user patterns must not get it
  (regex_problem refuses look-around anyway).
- Page rendering: build one `Templates` at start-up (`load_directory(.../astrala/templates)`) and share it.

## Requests for the lead
- None blocking. No change outside my files was needed; no contract additions.
- The brief's "Python HTTP tests" list is empty for WP-03 and the server binary is not part of this package, so no
  HTTP tests were run.
- Decide the user-facing text when grep receives a pattern this engine refuses (divergence 1).
