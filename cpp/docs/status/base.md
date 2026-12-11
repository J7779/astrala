# base — status

## Public headers (`cpp/include/astrala/base/`)
- `result.hpp` (contract, unchanged), `stream.hpp` (contract, unchanged)
- `json.hpp` — contract implemented in full. Additions: `Json::kMaxDepthCeiling` (1024), parse error contract
  (code "parse", status 400, "invalid JSON at byte N: reason"), `PythonDumpOptions`, `python_json_dumps()`,
  `python_float_repr()`.
- `text.hpp` — `is_valid_utf8`, `decode_utf8`, `append_utf8`, `encode_utf8`, `decode_utf8_all`, `utf8_length`,
  `repair_utf8`, `truncate_utf8`, `ascii_lower/upper`, `to_lower_ascii/to_upper_ascii`, `iequals`,
  `istarts_with/iends_with/icontains`, `trim/trim_left/trim_right/trim_chars`, `split` (str / char, maxsplit),
  `split_whitespace`, `split_lines`, `partition`, `join`, `replace_all`, `clean_line`, `parse_int<T>`,
  `parse_int_in<T>`, `parse_double`, `human_size`, `html_escape`.
- `encoding.hpp` — `base64_encode/decode`, `base64url_encode/decode` (`Padding::required/optional/forbidden`,
  strict), `hex_encode/decode`, `percent_encode` (quote), `percent_encode_plus` (quote_plus), `percent_decode`
  (unquote_to_bytes), `percent_decode_text` (unquote), `percent_decode_strict`, `parse_query` (parse_qsl),
  `build_query` (urlencode), `query_value`, `Url` + `parse_url` (urlsplit + hostname/port/username/password,
  strict), `Url::to_string`, `Url::host_port`, `is_ipv6_address`, `is_ipv4_address`.
- `clock.hpp` — `now_micros/now_millis/now_seconds/now_unix`, `monotonic`, `TestClock` (settable, advance),
  `Civil`, `to_utc`, `to_local`, `from_civil`, `Timespec`, `format_iso_utc` (datetime.isoformat, "+00:00" or "Z"),
  `format_iso_local`, `format_date_utc/local`, `parse_iso` (datetime.fromisoformat), `format_http_date`,
  `parse_http_date` (IMF-fixdate, RFC 850, asctime).
- `ids.hpp` — `random_fill`, `random_bytes`, `random_u64`, `random_below`, `token_urlsafe`, `token_hex`, `uuid4`,
  `uuid4_hex`, `constant_time_equals` (timingsafe_bcmp), `secure_wipe` (memset_s).
- `toml.hpp` — `toml::parse` (TOML 1.0 into Json).
- `fs.hpp` — `Fd` (owned fd: read_all with cap, write_all, sync), `safe_join`, `is_within`, `is_safe_name`,
  `open_beneath` (openat + O_NOFOLLOW_ANY + O_RESOLVE_BENEATH), `read_file` (cap, optional no-follow),
  `write_file_atomic`, `create_directories` (0700), `set_mode` (lchmod), `get_mode`, `free_space`, `TempDir`.
- `log.hpp` — `Level`, `Format`, `Options`, `configure`, `options`, `enabled`, `write`, `format_line`, `redact`,
  `debug/info/warning/error/critical` (std::format).
- `ini.hpp` — `ini::Document` (parse, text, has, section_names, header, get, raw, set_raw, update, remove, ensure),
  `encode_value`, `decode_value`.

base64/base64url for other libraries: `astrala/base/encoding.hpp` (`base64_encode`, `base64url_encode(bytes, pad)`,
`base64_decode`, `base64url_decode`).

## Python behaviour matched with a Python-generated corpus
`cpp/tests/base/gen_corpus.py` (run by ctest fixture `base_corpus` with `.venv/bin/python -I`, output in
`.test-data/cpp-base/`) generates, and the C++ tests compare byte for byte:
- JSON: 200 documents: `json.dumps(sort_keys=True, separators=(",",":"), ensure_ascii=False)`, `ensure_ascii=True`
  compact, `indent=2`; duplicate-key documents (Python dict: first position, last value).
- `json.dumps` compatibility: 3000 values x 9 option combinations (default, ensure_ascii False, sort_keys,
  compact separators, indent 2, indent 0, compact+sorted+UTF-8, indent with (", ", ": "), indent 4 sorted) = 27000
  byte comparisons; 5000 float bit patterns against `repr(float)` and `json.dumps(float)` (incl. inf/nan).
- `bytes.decode("utf-8", "replace")`: 300 byte strings (`repair_utf8`).
- `urllib.parse.urlsplit` (+ hostname, port, username, password, and which inputs raise ValueError): 416 URLs; all
  match. `quote`, `quote_plus`, `unquote`, `unquote_plus`, `parse_qsl` (keep_blank_values False/True),
  `urlencode`: 2100 cases; `base64.b64encode` / `urlsafe_b64encode`: 40.
- `datetime.isoformat()` (auto, seconds, milliseconds, microseconds, "Z" form), `date.isoformat()`,
  `email.utils.format_datetime(usegmt=True)`: 300 timestamps over years 1..9999; `datetime.fromisoformat`: 26
  strings (accept/refuse and value/offset).
- `tomllib`: 73 documents incl. `astrala.example.toml` and `deploy/astrala.server.example.toml`, TOML-spec-style
  documents and 54 invalid documents (redefinition rules as tomllib decides them).
- `astrala/redact.py` `redact()` (loaded standalone): 50 strings, all match.
- `astrala/presets.py` `Presets` (on a scratch file under `.test-data/cpp-base/ini-data`): 120 random documents
  plus random update/remove/ensure/set_raw sequences; `text()`, section names, `get`, `raw` after each step.

Intentional differences (documented in headers and tests):
- JSON: NaN/Infinity rejected when parsing; integers outside int64 become doubles (Python keeps big ints; the
  corpus has none); lone surrogate escapes become U+FFFD; a BOM is rejected. A Json cannot hold NaN/inf, so
  `python_json_dumps` never writes NaN/Infinity (`python_float_repr` does, for callers writing numbers themselves).
- URLs: `parse_url` rejects control characters, whitespace, backslashes and invalid UTF-8 (urlsplit strips or
  accepts them), and a bad port at parse time (Python raises only when `.port` is read).
- `parse_iso`: separators other than 'T', 't', ' ' are refused (Python 3.14 accepts any character); basic format
  ("20260102T030405") is not supported.
- TOML: integers outside int64 are an error (spec), tomllib keeps big ints; floats overflowing to inf are an error;
  inf/nan become the strings "inf"/"-inf"/"nan"; datetimes are kept as the string written in the file.
- INI: presets.py's legacy `orrery-` key rename is not part of `ini::Document` (belongs in the presets port).
- `redact` is ASCII-word-boundary based (Python `\b` is Unicode-aware; the corpus shows no difference).

## Tests
`test_base`: 48 test cases (+ ctest `base_corpus` fixture). Passing, zero warnings, in all configurations:
`cpp/build-base` (RelWithDebInfo), `cpp/build-base-asan` (ASan+UBSan), `cpp/build-base-rel` (Release), and a
ThreadSanitizer build `cpp/build-base-tsan` (`-DCMAKE_CXX_FLAGS=-fsanitize=thread`, no reports; covers the logger
with 4 writer threads, TestClock read from another thread, concurrent atomic writes).
Hostile input / mutation loops (fixed seeds): JSON 6000 iterations (accepted output must re-dump and re-parse
equal) + truncation at every offset + 1,000,000-deep nesting + 20000-key objects; TOML 6000 iterations +
truncation at every offset + deep arrays/inline tables + long dotted keys + 20000 keys; URL 3000; base64 2000;
clean_line 3000; truncate_utf8 3000; HTTP-date truncation; 20000 random doubles round trip.
Ported Python tests: tests/unit/test_engines.py test_zip_traversal_refused names and link cases (chained links),
tests/unit/test_media.py "../alice/…" and _safe_user names, tests/unit/test_redact.py POSITIVE/NEGATIVE/idempotent.

## Limits and constants
`Json::kMaxDepthCeiling` 1024 (ParseOptions default 128, 64 MiB); `text::kCleanLineMaxBytes` 8192;
`encoding::kMaxFormFields` 10000, `kMaxUrlBytes` 64 KiB; `ids::kMaxRandomBytes` 1 MiB, `kDefaultTokenBytes` 32;
`toml::kMaxBytes` 16 MiB, `kMaxValueDepth` 64, `kMaxKeyParts` 64; `fs::kDefaultReadLimit` 64 MiB,
`kMaxRelativePath` 4096; `log::kMaxMessageBytes` 16 KiB, `kDefaultMaxFileBytes` 5 MiB, `kDefaultKeep` 3.
Clock range: years 1..9999 (inputs outside are clamped).

## Not implemented / notes
- Nothing in the headers is a stub.
- `safe_join` is a check on paper (TOCTOU); `open_beneath` is the race-free way to open under a writable root.
- `secure_wipe` cannot reach copies a std::string made when it reallocated earlier.
- Log text format has no timestamp, as uvicorn's (the Mac app's server.log captures output as is).

## Files
`cpp/include/astrala/base/{json,text,encoding,clock,ids,toml,fs,log,ini}.hpp` (json.hpp: additions only),
`cpp/src/base/{CMakeLists.txt,utf8_internal.hpp,json.cpp,text.cpp,encoding.cpp,clock.cpp,ids.cpp,toml.cpp,fs.cpp,log.cpp,ini.cpp}`,
`cpp/tests/base/{main.cpp,gen_corpus.py,json_test.cpp,text_test.cpp,encoding_test.cpp,clock_ids_test.cpp,toml_test.cpp,fs_test.cpp,log_test.cpp,ini_test.cpp}`.

## Requests for the lead
- None outside base needed. `cpp/src/base/CMakeLists.txt` registers an extra ctest `base_corpus` (Python corpus
  generator, a FIXTURES_SETUP of test `base`) when `.venv/bin/python` exists; without it the corpus tests print
  SKIPPED.
- Media / ws private base64 copies can switch to `astrala/base/encoding.hpp`.
