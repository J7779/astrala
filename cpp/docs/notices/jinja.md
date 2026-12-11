# Notices: astrala_jinja (NP-05, chat-template interpreter)

| project | version | licence | upstream path | what was taken |
|---|---|---|---|---|
| Jinja2 | 3.1.6 | BSD-3-Clause | jinja2/lexer.py | token rules (operators, number/string/name patterns, whitespace control, lstrip_blocks / trim_blocks rules, raw blocks, balancing) translated to src/jinja/lexer.cpp |
| Jinja2 | 3.1.6 | BSD-3-Clause | jinja2/parser.py | statement and expression grammar, precedence, error messages translated to src/jinja/parser.cpp |
| Jinja2 | 3.1.6 | BSD-3-Clause | jinja2/runtime.py (LoopContext, Macro._invoke, Undefined), jinja2/sandbox.py, jinja2/utils.py (Cycler, Joiner, Namespace) | runtime semantics and messages in src/jinja/interp.cpp and builtins.cpp |
| Jinja2 | 3.1.6 | BSD-3-Clause | jinja2/filters.py, jinja2/tests.py | filter and test behaviour in src/jinja/builtins.cpp |
| MarkupSafe | 3.0 | BSD-3-Clause | markupsafe/__init__.py (escape) | the five-character HTML escape table |
| CPython | 3.14 | PSF-2.0 | Objects/unicodeobject.c, Objects/stringlib/unicode_format.h, Python/formatter_unicode.c | str method semantics, str.format field parsing, %-formatting and the format-spec mini-language, re-implemented in src/jinja/builtins.cpp |

BSD-3-Clause (Jinja2, MarkupSafe): Copyright 2007 Pallets. Redistribution and use in source and binary forms, with or
without modification, are permitted provided that the conditions of the BSD 3-Clause licence are met (the notice,
the conditions and the disclaimer retained; no endorsement by the copyright holder's name).
