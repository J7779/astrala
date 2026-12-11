# docs — archives and text extraction from documents (status)

Library `astrala_docs` (namespace `astrala::docs`), plus the PDFKit shim `astrala::platform::pdf_extract`
(compiled into `astrala_docs`) and the stand-alone program `astrala-docs-extract`.
Depends on `astrala/base/result.hpp` only (no `Json`, no other Astrala library). System libraries: zlib, libxml2
2.9.13 (SDK), PDFKit + Foundation (shim only, ARC), CoreFoundation (legacy charsets).

## What the Python app reads, and with what

| Where (Python) | Formats | Python package |
|---|---|---|
| `astrala/extract.py` `extract()` — chat attachments (`/api/attachments/extract`, 25 MB body cap) | PDF, DOCX/DOCM/DOTX, XLSX/XLSM/XLTX, CSV/TSV, PPTX/PPTM/POTX, EPUB, EML, RTF, text/code/Markdown/JSON/HTML (raw) | pypdf 7.3.0; stdlib `zipfile` + `xml.etree.ElementTree` (OOXML/EPUB — no python-docx/openpyxl/python-pptx anywhere), `csv` (Sniffer + reader), `email` (policy.default), own RTF scanner |
| `astrala/knowledge.py` `extract_doc()` — knowledge sources (files, folders, uploads, URLs, crawls; 20 MB per file) | PDF, DOCX (old regex reader), plain text, HTML by content → `tools._TextExtractor`; `.pptx .xlsx .epub .eml .rtf .json .jsonl .ndjson .md .markdown .html .htm` → `extract.extract(for_index=True, max_chars=5,000,000)`; images → macOS Vision OCR | pypdf, `zipfile` + `re`, `html.parser`, `json`, Vision (swiftc helper) |
| `astrala/extract.py` `readable_html()` — knowledge HTML, crawler pages, EPUB chapters, HTML mail | HTML | `html.parser.HTMLParser` |
| `astrala/tools.py` `_TextExtractor` + `web_fetch` — web fetch tool | HTML, charset from Content-Type | `html.parser`, codecs |
| `astrala/crawler.py` `_charset` | charset from header or `<meta charset>` | `re`, codecs |
| `astrala/dataops.py` — backups: write (deflate level 6, zip64 forced, fixed mtimes, mode 0600) and validate/restore (member cap 200,000, ratio 200 above 1 MiB, refuses links/devices/encryption/other methods, names) | ZIP | `zipfile` |
| `astrala/features/workspace.py` skill upload (zip of SKILL.md, ≤100 files, ≤4 MiB), `astrala/dataops.py` account export (zip writer) | ZIP | `zipfile` |
| `astrala/engines.py` `safe_extract` (engine downloads) | ZIP and **tar.gz** | `zipfile`, `tarfile` |
| Python tests with fixtures | `tests/unit/test_chatx.py` (docx/xlsx/pdf/csv/entity/bomb), `tests/unit/test_knowledgex.py` (pptx/html/epub/eml/rtf/jsonl/md) — fixtures are built in the tests; `tests/fixtures/` holds no documents | — |

Limits the Python code enforces (and this port keeps): `MAX_CHARS` 200,000 (attachment text, PDF/CSV/XLSX loop
stops), `KB_MAX_CHARS` 5,000,000 (knowledge), `MAX_MEMBER` 40 MiB / `MAX_UNZIPPED` 120 MiB (decompressed zip
parts), `MAX_ROWS` 20,000 rows per sheet, 2,000 columns per row, PPTX/EPUB/RTF stop after `MAX_CHARS*25`, DOCTYPE
or ENTITY in any OOXML/EPUB XML part → refused, Readable: 2,000 links, 20,000,000 emitted chars, title 300; JSON
flatten: 5,000 keys / 20,000 items per level; e-mail: first 25 MiB, 50 attachment names, headers 500 chars; CSV
field limit 131,072 (csv module default); file name 200 chars. Python enforces **no** page-count, nesting or
decompressed-size cap on PDFs and none at all in the knowledge DOCX reader (`zipfile` read without cap).

## Format table

| Format | Python package replaced | C++ approach | Differences in output (measured on the fixtures) |
|---|---|---|---|
| ZIP read | `zipfile` | hand-written APPNOTE reader (`zip.cpp`), zlib raw inflate, strict central-directory validation, streamed with caps | none in content; stricter refusals (below) |
| ZIP write | `zipfile` | hand-written writer, zlib deflate, patching local headers (no data descriptors), zip64 on demand / forced | CPython reads every archive written (stored, deflated, UTF-8 names, zip64 local extra, 70,000 entries → zip64 end records), timestamps and methods round-trip (`tests/docs/check_written_zips.py`) |
| gzip | `gzip` | zlib, one-shot, multi-member, zero padding allowed, output cap | header mtime 0 (Python writes the time) |
| DOCX (attachment) | `zipfile` + ElementTree | libxml2 SAX → own tree, same walk (paragraphs, tabs, br/cr, tables `\| a \| b \|`, instrText/delText dropped; headers, footers, footnotes, comments **not** included — as Python) | identical |
| DOCX (knowledge) | `zipfile` + `re` | same regex logic on the inflated `word/document.xml` (no entity decoding, not stripped — as Python) | identical; now capped at 40 MiB |
| XLSX | `zipfile` + ElementTree | shared strings (incl. rich runs and phonetic `<rPh>` text, as `iter()` does), inline strings, booleans, cached values only (formulas never shown), numbers and dates left as stored, `## Sheet: name`, tab-joined, workbook order via rels | identical |
| PPTX | `zipfile` + ElementTree | slides sorted by number, `a:t`/`a:br` per paragraph, notes (digit-only paragraphs dropped), `## Slide n` | identical |
| EPUB | `zipfile` + ElementTree + `html.parser` | container → OPF → spine order, chapters through readable_html | identical |
| PDF | pypdf `PdfReader`/`extract_text` | PDFKit `PDFDocument initWithData` / `PDFPage.string` in `src/platform/pdf_text.mm` (ARC, `@autoreleasepool` per document and page), `[page N]` markers as Python | simple PDFs (test generator, multi-page, empty page, owner-password-only AES-128): identical. cupsfilter text PDF: PDFKit joins consecutive text lines into one line separated by spaces and drops pypdf's padding spaces and blank lines (py 76 lines / 5,902 bytes vs C++ 5 lines / 1,879 bytes for 2 pages); the words and their order are identical (whitespace-normalised equality is asserted). Effect on knowledge chunks: fewer paragraph breaks, so `chunk_text` splits such PDFs at sentence ends instead of blank lines; `[page N]` locators unchanged. Damaged-PDF message reads "(PDF)" instead of "(PdfReadError)". |
| CSV / TSV | `csv.Sniffer` + `csv.reader` | port of CPython 3.14 Sniffer (both stages, possessive quote body, preference order) and the `_csv.c` reader state machine (quotes, doubled quotes, CR/LF rules, field limit) | identical on all fixtures incl. multi-line quoted fields, blank rows, lone CR (→ damaged, as Python) |
| Plain text / code / Markdown | codecs | UTF-16 with BOM, UTF-8(-sig), cp1252 fallback with the 2 % control-character rule, own tables generated from CPython | identical |
| HTML readable (`readable_html`) | `html.parser` | libxml2 HTML parser (locked down) walked iteratively as start/text/end events, same Readable logic and `_tidy` | identical on the fixtures. Known structural differences: libxml2 builds a tree (implied/auto-closed tags; an unclosed `<nav>` ends at its parent instead of swallowing the rest of the page), `<br/>` counts as `<br>` (Python adds a paragraph break for the self-closing form), HTML4 entity table instead of HTML5's, the 20,000,000 emit cap counts bytes |
| HTML fetch text (`_TextExtractor`) | `html.parser` | same events, same rules (links " (http…)") | identical; title is not unescaped a second time (Python's `html.unescape` on an already-decoded title) |
| JSON / JSONL (knowledge) | `json` | own small reader (NaN/Infinity, duplicate keys, 4,300-digit ints) and Python `str()` formatting (`repr(float)` rules, True/None) | identical on the fixtures; documents nested deeper than 256 stay raw text (Python ~990) |
| Markdown front matter (knowledge) | `re` | hand port | identical |
| RTF | own scanner in `extract.py` | hand port | identical |
| EML | `email` (policy.default) | own MIME subset: unfolding, RFC 2047 B/Q words, parameters, nested multipart (depth 32, 10,000 parts), base64, quoted-printable, charsets | identical on the fixtures (Python's test message, QP+base64+encoded words, plain). Address headers are not re-formatted as `email.headerregistry` would for unusual input; RFC 2231 `filename*=` not decoded |
| Charsets | codecs (`bytes.decode(cs, "replace")`) | UTF-8/ASCII/latin-1/cp1252/UTF-16 exact; others via CoreFoundation IANA names | CF rejects invalid input as a whole → falls back to UTF-8 with replacement (Python replaces per character) |
| Images (knowledge) | Vision OCR via swiftc helper | **not implemented** | refused with code `unsupported`, message starts "NOT IMPLEMENTED" |
| tar.gz (engine downloads) | `tarfile` | **not implemented** (not in this brief) | — |

Deliberate deviations (asserted in `deviations_are_the_documented_ones`):
- **Content sniffing first**: a ZIP with an extension that is not a ZIP format is opened and classified by its
  members (`word/document.xml` → docx, `xl/workbook.xml` → xlsx, `ppt/presentation.xml` → pptx,
  `META-INF/container.xml` → epub; warning `format_sniffed_from_content`). Python refuses such files as
  "archive not supported". `{\rtf` → RTF and `%PDF-` → PDF regardless of extension (Python does the PDF one too).
  In knowledge mode a `%PDF-` file named `.txt` is read as PDF (Python indexes the raw PDF bytes as text).
- ZIP reading is stricter than CPython: unsafe names (`..`, absolute, drive letter, backslash, NUL, empty or `.`
  components), symlink/device members, encrypted members, duplicate names and overlapping entries make the whole
  archive invalid; a ratio cap (250:1 above 1 MiB) applies; the knowledge DOCX reader is capped like the others.
  For documents all such failures surface as Python's `Damaged` messages ("The file is not a valid DOCX document.",
  "A part of the document is too large when unpacked.").
- XML parts deeper than 256 levels or with more than 512 attributes on one element are refused (ElementTree has no
  such limit).

## Public API

`astrala/docs/zip.hpp`
- `ZipReader::open(span, ZipLimits)`, `ZipReader::open_file(path, ZipLimits)` — whole central directory validated
  (offsets inside the file, local header name = directory name, no overlap, no data inside the directory, no
  duplicates, name safety, no links/devices/encryption/multi-disk), zip64 and prepended data read, CP437 / UTF-8 /
  Info-ZIP unicode-path names.
- `entries()`, `find(name)`, `total_read()`, `read(entry)`, `stream(entry, sink)` — per-entry / total
  decompressed caps and ratio cap checked before inflating, output may never exceed the declared size, CRC-32 checked.
- `zip_name_problem(name)`.
- `ZipWriter::to_memory(deterministic)`, `ZipWriter::to_file(path, deterministic)` (O_EXCL, O_NOFOLLOW, 0600, fsync),
  `add`, `add_directory`, `begin`/`write`/`end` (streaming), `finish`, `take`; `ZipEntryOptions{method, level, mtime,
  external_attr, force_zip64}`.
- `crc32`, `gzip_compress`, `gzip_decompress(data, max_out)`, `as_bytes`.

`astrala/docs/xml.hpp`
- `parse_xml(span, XmlLimits) -> Result<XmlNode>`; `XmlNode::attr / attr_any_ns / leading_text`; `xml_iter`.
- `parse_html(utf8, HtmlHandler&, HtmlLimits)`; `detail::xml_entity_loader_calls()` (test hook).

`astrala/docs/html_text.hpp`
- `readable_html(utf8)`, `fetch_html_text(utf8)`, `charset_from_content_type`, `charset_from_meta`, `decode_charset`.

`astrala/docs/extract.hpp`
- `extract_text(bytes, filename_hint, Purpose::{attachment|knowledge}, ExtractLimits) -> Result<Extracted{name, kind,
  text, chars, truncated, pages, slides, sheets, title, date, tags, warnings}>`; errors `unsupported` (415),
  `damaged` (422), `limit` (413).
- Building blocks: `decode_text`, `sniff_csv_delimiter`, `read_csv`, `rtf_to_text`, `strip_front_matter`,
  `json_lines_text`, `email_text`, `doc_type`.

`astrala/platform/pdf_text.hpp`
- `pdf_extract(span, PdfLimits) -> Result<PdfText{page_count, pages}>`, `pdf_pages(span, PdfLimits)` — errors
  `locked` (password needed; the empty password is tried first as pypdf's `decrypt("")`), `damaged`, `limit`.

Program `astrala-docs-extract [--knowledge] [--name <upload name>] <path>` (`src/docs/extract_main.cpp`): prints
`ok <kind> <pages|-> <truncated> <chars>\n<text>` (exit 0) or `error <code> <status>\n<message>` (exit 2); 64 usage,
66 unreadable input. **PDFKit and libxml2 parse hostile input inside the calling process**; this program is the
entry point for running extraction in a short-lived, sandboxed child (to be started by the `proc` library with an
argument vector, time and memory limits). Registered as ctest `docs_extract_main`.

## Hardening of XML / HTML

- XML: SAX2 handler of our own; `internalSubset`/`externalSubset`/`entityDecl`/`getParameterEntity` stop the parser
  (any DOCTYPE is refused, so no entity definitions, no parameter entities, no billion laughs), `getEntity` returns
  only the five predefined entities, `resolveEntity` refuses; options `NONET|NOERROR|NOWARNING|NOCDATA`, never
  `NOENT`, `DTDLOAD`, `XINCLUDE` or `HUGE` (`XML_PARSE_NO_XXE` does not exist in libxml2 2.9.13); the process-wide
  external entity loader is replaced once by one that refuses everything and counts calls; caps: 64 MiB input,
  depth 256, 4,000,000 nodes, 512 attributes per element. OOXML parts additionally get Python's byte pre-scan.
- HTML: `htmlCtxtReadMemory` with `RECOVER|NONET|NODEFDTD|NOERROR|NOWARNING|IGNORE_ENC` on UTF-8, 32 MiB / 4,000,000
  node caps, iterative tree walk (200,000 nested `<div>` tested).
- Proof of no file / network access (`xml_refuses_doctype_entities_and_never_fetches`, `html_events_and_lockdown`):
  entities and DTDs pointing at a marker file under `.test-data/cpp-docs/` and at a loopback listener
  (127.0.0.1, ephemeral port chosen by the kernel — the brief gave no port range; closed at test end) — no
  connection arrives, the marker text never appears, the loader counter does not move; XInclude elements stay inert.

## Tests

`cpp/tests/docs/`: `zip_test.cpp` (10 tests), `xml_test.cpp` (6), `extract_test.cpp` (12), `fixture.hpp`
(fixtures, scratch, fixed-seed xorshift PRNG and mutator), `make_fixtures.py` (generator), `check_written_zips.py`
(CPython reads our archives). 28 test cases + ctest `docs_extract_main`:
- RelWithDebInfo (`cpp/build-docs`): 28 tests, 0 failed; ctest 2/2.
- ASan+UBSan (`cpp/build-docs-asan`): 28 tests, 0 failed; ctest 2/2.
- Release (`cpp/build-docs-rel`): 28 tests, 0 failed; ctest 2/2. Zero warnings in all three.
- ThreadSanitizer once (`cpp/build-docs-tsan`, `-DCMAKE_CXX_FLAGS=-fsanitize=thread` and the OBJCXX/linker
  equivalents): `concurrent_extraction_is_consistent` (4 `std::jthread`s × 40 extractions of DOCX/XLSX/HTML/PDF/EPUB/
  JSON) — no reports.
- Fixtures: 75 inputs (51 with Python outputs, 24 raw zip/gzip archives) in `tests/docs/fixtures/` (2.1 MB), generated with CPython 3.14 stdlib `zipfile`,
  `gzip`, `struct`, **pypdf 7.3.0** (reference PDF extraction and AES-128 encrypted PDFs) and `/usr/sbin/cupsfilter`
  (text → PDF), offline. Expected outputs are what `astrala.extract.extract`, `astrala.knowledge.extract_doc`,
  `readable_html` and `tools._TextExtractor` produced from the same bytes; every fixture is compared exactly (PDFs:
  whitespace-normalised) in both purposes. Differences are written to `.test-data/cpp-docs/run-*/differences.txt`
  (empty on the final run). Regenerate: `ASTRALA_DATA=.test-data/cpp-docs/pydata .venv/bin/python -I
  cpp/tests/docs/make_fixtures.py`.
- Ported expectations: all of `tests/unit/test_chatx.py` extraction tests (docx paragraphs/tabs/tables/fields, xlsx
  sheets/shared strings/cached formula values, pdf pages, csv/tsv/markdown/code/json kinds, cp1252, truncation,
  binary refusals, entity refusals, zip bomb with a 1 MiB member cap, damaged files) and the format tests of
  `tests/unit/test_knowledgex.py` (pptx text/notes/guards, readable html, epub spine order, eml, rtf, jsonl, deep
  json, front matter, composer keeps raw HTML/Markdown) plus the `[page N]` layout `chunk_text`/`_locate` rely on.
- Hostile inputs: zip ratio bomb (60 MiB of zeros in 60 KB, refused before inflating), nested zip bomb (inner archive
  returned as bytes, never expanded), total-size bomb (130 × 1 MiB vs 120 MiB), lying sizes (smaller and larger),
  bad CRC, overlapping entries, duplicate entries, seven unsafe-name kinds, symlink member, encrypted flag, invalid
  UTF-8 name with the UTF-8 flag, sizes near 4 GiB, offsets past the directory, impossible entry counts, embedded
  NULs; XML billion laughs, external general and parameter entities (file and loopback http), external DTD,
  undefined entities, XInclude, 100,000-deep nesting, node/attribute/size caps, invalid UTF-8; HTML deep nesting.
- Truncation: zip fixture at every byte offset (and front-trimmed), XML at every offset, HTML at every offset,
  gzip at every offset, and 13 document fixtures at ~600 offsets each in both purposes.
- Mutation loops (fixed seeds, under ASan+UBSan too): zip 6,000; gzip 3,000; XML 5,000; HTML 5,000; front door over
  18 seeds 16,950; XML parts mutated inside valid OOXML/EPUB archives 6,000 — 41,950 iterations. Inputs are written
  to `.test-data/cpp-docs/crashes/pending-*` before parsing and removed after: the folder is empty, i.e. no crash in
  our code, libxml2 or PDFKit. (PDFKit prints "CoreGraphics PDF has logged an error" for broken PDFs; harmless.)

## Constants

zip: `kZipMaxEntryBytes` 40 MiB, `kZipMaxTotalBytes` 120 MiB, `kZipMaxEntries` 200,000, `kZipMaxRatio` 250,
`kZipRatioFloor` 1 MiB, `kZipMaxNameBytes` 1,024, `kZipChunk` 64 KiB, central directory ≤ 256 MiB.
xml: `kXmlMaxInputBytes` 64 MiB, `kXmlMaxDepth` 256, `kXmlMaxNodes` 4,000,000, `kXmlMaxAttributes` 512,
`kHtmlMaxInputBytes` 32 MiB, `kHtmlMaxNodes` 4,000,000. html_text: links 2,000, emit 20,000,000 bytes, title 300,
meta-charset window 4,096. extract: `kAttachMaxChars` 200,000, `kIndexMaxChars` 5,000,000, `kMaxInputBytes` 64 MiB,
`kSheetMaxRows` 20,000, `kSheetMaxWidth` 2,000, `kCsvFieldLimit` 131,072, `kCsvSniffChars` 4,096,
`kDecodeProbeBytes` 8,192, `kNameMaxChars` 200, `kFrontMatterMaxChars` 20,000; JSON depth 256; e-mail 25 MiB, depth
32, 10,000 parts. pdf: `kPdfMaxBytes` 200 MiB, `kPdfMaxPages` 10,000, `kPdfMaxTextBytes` 64 MiB.

## Not implemented

- OCR of images for knowledge bases (`extract.ocr_image`, macOS Vision) — refused with "NOT IMPLEMENTED …".
- tar / tar.gz reading (`engines.safe_extract`) — not part of this brief.
- Caller policies stay with the callers' ports: dataops' member allow-list, case-folded duplicate and
  file-vs-folder checks, manifest checks; the skill-upload filters (`__MACOSX`, 100 files, 4 MiB); `web_fetch`'s
  "URL/Status/Title" header and `max_chars` cut. They can be built on `ZipReader::entries()` / `stream()` and
  `fetch_html_text()`.

## Files

`cpp/include/astrala/docs/{zip,xml,html_text,extract}.hpp`, `cpp/include/astrala/platform/pdf_text.hpp`,
`cpp/src/docs/{CMakeLists.txt,text_util.hpp,text_util.cpp,zip.cpp,xml.cpp,html_text.cpp,formats.cpp,json_lines.cpp,
email.cpp,extract.cpp,extract_main.cpp}`, `cpp/src/platform/pdf_text.mm`, `cpp/tests/docs/{main.cpp,fixture.hpp,
zip_test.cpp,xml_test.cpp,extract_test.cpp,make_fixtures.py,check_written_zips.py,fixtures/}`, this file.

## Requests for the lead

- `src/platform/pdf_text.mm` is compiled into `astrala_docs` (from `src/docs/CMakeLists.txt`, with `-fobjc-arc`
  set on that file) because there is no `platform` library target; move it if one appears.
- `xmlSetExternalEntityLoader` is process-wide: every libxml2 user in the server inherits the refusing loader
  (intended). No other library should call it.
- A `-DASTRALA_TSAN=ON` option in `cmake/Hardening.cmake` would make the thread-sanitizer run reproducible without
  passing raw flags.
- The `proc` library should host `astrala-docs-extract` (sandbox profile without network, read-only access to the
  one input file, CPU/memory limits) for PDFs and other untrusted uploads.
