# knowledgex — knowledge-base upgrades (handoff)

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## Files
- Changed (all earlier behaviour kept; `tests/unit/test_knowledge.py` 5/5 and `tests/unit/test_chatx.py` green after every change):
  `astrala/knowledge.py`, `astrala/extract.py`.
- New: `astrala/knowledgex.py` (tables, metadata, filters, rewrite, parents, IVF, test-set scoring), `astrala/rerank.py`,
  `astrala/crawler.py`, `astrala/features/knowledgex.py` (routes, agent tools, folder watcher, retention),
  `static/js/pages/studio/knowledgex.js` (Agent Studio tab "Knowledge+"), `static/css/knowledgex.css`,
  `tests/unit/test_knowledgex.py` (19), `tests/unit/test_crawler.py` (6), `tests/integration/test_knowledgex_server.py` (4),
  `tests/ui/test_ui_knowledgex.py` (2).
- Own tables (created by `knowledgex.ensure(db)` from `Knowledge.__init__` and by the feature SCHEMA; all idempotent, additive):
  `kbx_chunks, kbx_docs, kbx_sources, kbx_edits, kbx_pages, kbx_testsets, kbx_temp`. No change to `db.py`.

## What exists and how it was tested
1. **Reranking** (`rerank` off | fallback | model, `rerank_model` per KB). Built-in: first-stage reciprocal rank blended with
   query-term coverage, bigram phrases, proximity, exact phrase. Model: Jina/Cohere-style `POST /v1/rerank`, then `/rerank`, on any
   provider that has an HTTP `base_url` (llama.cpp `--reranking`, TEI, vLLM, LocalAI…); any failure falls back with a note. Test panel
   shows "Before (first stage)" vs "After reranking" with position changes. Tests: `test_fallback_rerank_*`, `test_model_rerank_*` (MockTransport),
   `test_search_with_rerank_reports_before_order`, integration `test_local_end_to_end`, UI test.
2. **Query rewriting / multi-query / small-to-big / filters.** `rewrite` (off by default) + `multi_query` 0–3 share ONE model call
   (`rewrite_model` or the default chat model, temperature 0, 200 tokens, 30 s timeout); failures fall back to the question as asked.
   `parent_tokens` returns the surrounding section (same document + heading) within the budget, overlap removed, duplicates dropped,
   matched chunk kept in `match`. Filters `source / type / tag / date_from / date_to` (front-matter tags, source tags, email/HTTP/file dates).
   Tests: `test_rewrite_uses_context_and_multi_query`, `test_rewrite_failure_is_harmless`, `test_small_to_big_returns_parent_section`,
   `test_filters_by_source_type_tag_date`; integration filter checks.
3. **Formats** (`extract.py`, all through the existing zip caps and entity refusal): PPTX (slides + notes), readable HTML (no
   script/style/nav/footer; headings kept; `for_index` only — the chat composer still gets raw HTML), EPUB (spine order; XHTML read as HTML,
   no DTD processing), Markdown front matter (tiny YAML subset, no anchors), JSON/JSONL flattened to `path: value`, `.eml` (headers, text
   or readable HTML body, attachment names only), RTF (control-word stripper). **Images: OCR via macOS Vision** through a ~10-line Swift
   helper compiled once with `swiftc` into `data/runtime/` (verified headless here: 0.13 s per image warm; needs Xcode command-line tools;
   otherwise a clear "not available" error). **Audio**: through `astrala/media.py` speech-to-text when a model is set up, else a clear error.
   Tests: `test_pptx_text_notes_and_guards` (entity + 40 MB zip-bomb refused), `test_html_readable_epub_eml_rtf_json_front_matter`,
   `test_audio_through_transcriber_and_missing_engine`, `test_image_ocr_with_vision` (ran, not skipped).
4. **Crawler**: depth ≤ 5, pages ≤ 500, same-site (forced in server mode), path prefix, delay (≥ 0.5 s in server mode) + robots
   Crawl-delay, robots.txt per RFC 9309 (5xx = disallow), server mode via `netguard.safe_fetch` (every redirect hop re-checked),
   local mode own redirect loop with static checks; content types html/xhtml/text/markdown/pdf; size cap; canonical dedupe (normalised URL,
   `rel=canonical`, identical text); `noindex/nofollow`; ETag/Last-Modified incremental re-crawl; progress in the job line; Cancel.
   Tests: `test_crawl_local_site`, `test_incremental_recrawl_uses_etag`, `test_page_limit_and_progress`,
   `test_server_mode_refuses_private_and_redirect_to_private` (public host 302 → `http://127.0.0.1/` refused), `test_crawl_source_through_knowledge`;
   integration crawl of a local site (robots honoured, redirect followed) and server-mode refusal.
5. **Watched folders** (file/folder sources; admin-only in server mode): poll every 5 s (`ASTRALA_KBX_WATCH_POLL`), act when two scans
   agree (debounce), re-index only changed files, remove deleted files' chunks, status line per source. Integration: change/add/delete
   picked up; builder refused (403), admin allowed.
6. **Chunk viewer/editor + citations + test sets.** Browse/search/paginate chunks, edit (re-embeds that chunk), disable; edits are re-applied
   after re-index while the original chunk text is unchanged. Each chunk stores document, char range, page, heading; `public_sources`
   now returns `chunk_id, source_id, doc, url, page, start, end`. Deep link `#/agents/<agent>/knowledgex/<kb>/<chunk>` opens the cited
   excerpt with context. Test sets: questions + expected sources → recall@k / MRR, last 10 runs with their settings for comparison.
7. **Scale + chat with this file.** BM25 scoring vectorised and top-k via argpartition. IVF index (numpy spherical k-means) chosen
   automatically from 250k vectors (or forced). Benchmark (M-series Mac, 384-dim, 100 queries):

   | vectors | IVF build | exact top-10 | IVF top-10 | IVF recall@10 |
   |---|---|---|---|---|
   | 20k | 0.4 s | 0.56 ms | 0.32 ms | 0.72 |
   | 100k | 0.8 s | 1.49 ms | 1.04 ms | 0.91 |
   | 200k | 1.1 s | 3.12 ms | 2.08 ms | 0.97 |

   End-to-end `Knowledge.search` on 200k chunks (120 words each): exact bm25 9.0 ms, dense 9.4 ms, hybrid 9.9 ms; first index load 9.2 s.
   With IVF: 10–12 ms and 14.3 s load. **Decision:** exact (BLAS) search already stays fast to 200k, so "auto" stays exact there; IVF is for
   larger bases. "Chat with this file": temporary hybrid base per account + chat (≤ 10 files), agent tool `chat_file_search`, removed after
   7 days or when the chat is gone (`maintenance`). Tests: `test_ivf_recall_and_auto_switch`, `test_search_uses_ivf_when_forced`,
   integration `test_local_chat_with_this_file`, `test_server_mode_chat_files_are_private`.
8. Agent tools (registered in `startup`): `knowledge_lookup` (filters; available when the agent has knowledge) and `chat_file_search`.

Totals run: unit 25 (+5 existing knowledge), integration 4, UI 2 (1280 light, 390 dark; no console errors) — all pass.

## Not done / known issues
- Model reranking through a *managed* llama.cpp model (Astrala-launched `llama-server`) is not wired: it needs `--reranking` and a lease;
  point a custom provider at a rerank server instead.
- The built-in agent auto-retrieval does not pass conversation context yet, so rewriting works in the test panel and via `search(context=…)` only (see requests).
- Copied agents (`copy_kb`) do not copy knowledgex metadata (filters on type/tag/date fall back to defaults until re-index).
- Test panel/test sets use unsaved settings as overrides; the agent uses saved settings.

## Routes (all with explicit POLICY)
| route | min role |
|---|---|
| POST/GET `/api/kbx/chatfile`, POST `/api/kbx/chatfile/query`, DELETE `/api/kbx/chatfile/{kb_id}` | user (+ chat ownership) |
| GET `/api/kbx/{kb}/info`, POST `/api/kbx/{kb}/query`, POST `/api/kbx/{kb}/crawl`, POST `/api/kbx/{kb}/cancel` | builder (+ agent edit right) |
| PATCH `/api/kbx/{kb}/sources/{sid}` (watch: admin in server mode) | builder |
| GET `/api/kbx/{kb}/sources/{sid}/chunks`, GET/PATCH `/api/kbx/{kb}/chunks/{cid}` | builder |
| GET/PUT `/api/kbx/{kb}/testset`, POST `/api/kbx/{kb}/testset/run` | builder |

No new dependencies (Swift toolchain optional, macOS only).
