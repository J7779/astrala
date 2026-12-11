# NP-05 jinja: chat-template interpreter and the `template` helper

## Header published (2026-12-09)
`cpp/include/astrala/jinja/template.hpp`, library `astrala_jinja` (namespace `astrala::jinja`):
`render(source, context Json, Options) -> Result<std::string>`, `check_syntax(source, Options) -> Status`,
`python_error_class(code)`. `Options` carries `Limits` (source/output chars, big number, nesting, call depth,
steps, time, value bytes) and the environment switches (trim_blocks, lstrip_blocks, keep_trailing_newline,
bounded = template.py's Bounded checks, namespace_refuses_underscore = transformers 5.x, strftime_now clock).
Error codes are listed in the header (extended additively since: runtime, assertion, filter_argument, key, index,
attribute, overflow, assert, runtime_error, python_syntax, encoding).

## What exists (2026-12-09)
- `cpp/src/jinja/`: `text.cpp` (Python str predicates and case mapping via CoreFoundation), `lexer.cpp`
  (jinja2 lexer.py), `parser.cpp` (parser.py), `interp.cpp` (statements, expressions, scoping, sandbox, Bounded
  checks, limits), `builtins.cpp` (all jinja2 filters/tests, str/list/dict methods, globals, str.format,
  %-formatting), `template.cpp` (entry points; renders on a 64 MiB-stack thread), `template_main.cpp` (the helper).
- `template` helper program at `<build>/helpers/template` (where `ProcessHelperHost::program("template")` looks),
  built on NP-02's helperkit: method `render {template, messages, add_generation_prompt, bos_token, eos_token,
  extra} -> {text}`, error code `template` with template.py's texts, `bad_request` for a second render in the same
  process, `unknown_method` from helperkit. Like template.py it limits its CPU time and sets an alarm; a time,
  step or memory limit ends the process (exit 77, as template.py's watchdog), so the host reports its own
  "stopped" text exactly as for the Python helper.
- Environments: default `Options` = template.py's bounded sandbox (ImmutableSandboxedEnvironment, trim_blocks,
  lstrip_blocks, loopcontrols, `generation` tag, tojson with template.py's argument order, raise_exception,
  strftime_now, bounded range and the Bounded `* ** % +` / argument checks). `bounded = false,
  namespace_refuses_underscore = true` = transformers 5.26's chat-template environment (sandbox MAX_RANGE 100000,
  TemplateNamespace refusal). NP-01 must still assemble the transformers context itself (messages, tools,
  documents, add_generation_prompt, special tokens, chat_template_kwargs, reasoning aliasing) and pick the template
  (named templates, processor templates) as transformers does; that is caller logic, not interpreter logic.

## Language coverage
Statements: if/elif/else, for (tuple targets, `if` filter, else, recursive with loop(), loop.index/index0/
revindex/revindex0/first/last/length/depth/depth0/previtem/nextitem/cycle/changed), set (names, tuples, namespace
attributes, block set with filters), macro (defaults, varargs, kwargs, caller, late binding), call blocks with
arguments, filter blocks, with, block (rendered in place), break/continue, raw, comments, whitespace control,
generation. include/import/from/extends fail as jinja2 does without a loader (TypeError "no loader ...").
Expressions with Python's precedence and truthiness (`-2**2 == 4` as jinja2), chained comparisons, `in`, `~`,
conditional expressions (missing else = undefined), slicing with Python semantics, literals incl. 0x/0o/0b and `_`.
All 54 jinja2 filters exist; all 39 tests. str methods (strip family, split/rsplit/splitlines, startswith/endswith
with tuples and bounds, find/rfind/index/rindex/count, replace, join, center/ljust/rjust/zfill, partition,
removeprefix/suffix, case methods incl. final sigma, is* predicates, expandtabs, format, format_map), list/tuple
index/count/copy, dict get/items/keys/values/copy, range attributes, int/float real/imag/numerator/denominator.
Sandbox: dunder and `_`-private namespace attributes give the unsafe undefined (SecurityError on use, same message);
mutating list/dict methods are unsafe; str.format / format_map run through the sandbox for `.attr` / `[key]`.

## Goldens (byte-for-byte; provenance)
Script: throwaway, in the NP-05 scratchpad (`collect.py`, `envs.py`, `gen_models.py`, `gen_features.py`), run with
`.venv/bin/python -I` (jinja2 3.1.6, transformers 5.26.0); never in the repository. strftime_now is fixed at
2026-12-09 14:05:09 on both sides. The bounded environment is template.py's own `_bounded_environment` code, read
from cpp/helpers/template.py between its copy markers and executed.
- `cpp/tests/jinja/fixtures/models.json` (1.1 MB): every chat template on this machine (43 distinct texts: the HF
  cache's tokenizer_config.json / chat_template.jinja / chat_template.json, GGUF `tokenizer.chat_template` read
  from the GGUF headers in ~/.cache/huggingface (hub and astrala-converted), tests/fixtures/templates/*.jinja,
  cpp/tests/feat_modelsx/fixtures/templates.json, tests/fixtures/llamacpp_props.json, and template string literals
  inside the installed mlx_vlm / mlx_lm / mlx_audio packages) x 28 contexts (system prompts, multi-turn, empty and
  long messages, unicode, tool definitions, tool calls with dict and JSON-string arguments, parallel calls, tool
  results, content parts with images / image_url, reasoning_content / thinking, inline <think>, assistant-last
  prefill, developer role, documents, enable_thinking on/off) x add_generation_prompt on/off, in the bounded
  environment, and the real model templates again in transformers' environment: 2828 cases (2095 outputs, 733
  errors). Two hostile repository templates (concat_grow, slow_loop) are not rendered by Python (template.py's
  Bounded checks do not cover `~`, so jinja2 grows the value to 1 TB; the helper process is killed by its
  watchdog); the C++ bound tests cover them.
- `cpp/tests/jinja/fixtures/features.json` (0.1 MB): 557 hand-written feature cases (218 of them errors, compared
  by Python exception class, and by message for TemplateError and SecurityError), 545 bounded + 12 transformers.

Result: models 2828/2828 equal; features 537 equal, 20 deliberate refusals (listed in tests/jinja/golden.hpp, each
an "unsupported" error naming the construct), 0 differences.

## Safety bounds (jinja::Limits, every one a named constant)
source 200 000 code points (and valid UTF-8); parser nesting 200 (statement blocks, brackets, unary chains and
left-deep chains `a+b+...`, `x.a.b`, `x|f|g`, all count); macro call depth 100; total C++ recursion 3000 frames on a
64 MiB thread stack; 20 M interpreter steps; 5 s wall clock; 400 000 output code points (top level only);
64 MiB of values allocated per render (monotonic charge) and 64 MiB per string; container nesting 1000 at
assignment; format widths 64 Mi. Reference cycles (frame -> macro -> closure frame, ns.self = ns, loops stored in
namespaces) are broken when a render ends, and namespace chains are freed flat. No file, environment, network
or clock access except `strftime_now` (Options hook, else localtime).

## Not covered (each is an "unsupported" error naming it, never different output)
integers beyond int64 (Python's big ints); printing bound methods, generators and other objects whose Python str is
a memory address; Markup arithmetic/joins and `autoescape` blocks; pprint, random, striptags, urlize, wordwrap,
xmlattr, lipsum; str.encode/translate/maketrans, casefold/isnumeric/isidentifier on non-ASCII text, non-ASCII
identifiers, `\N{...}` escapes; `self` beyond printing it (blocks through self); tojson(sort_keys) with non-string
keys; round() of an int to negative digits; zero padding combined with a thousands separator; sameas on numbers and
strings (object identity). Error *messages* other than raise_exception, sandbox, Bounded and the helper's own texts
are descriptive and not byte-equal to jinja2. Not verified: leak freedom by a leak checker (macOS ASan has no
LeakSanitizer; cycles are broken by construction and tested only for termination).
