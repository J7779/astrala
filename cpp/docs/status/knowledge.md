# WP-08 knowledge (feat_knowledge): status

Status: see "Changes since the first report" at the end for the current state. `test_feat_knowledge` has 29 tests,
and all of them pass in Debug, ASan/UBSan, Release and TSan.

## API for other packages

Library `astrala_feat_knowledge` (namespace `astrala::feat_knowledge`), headers in `cpp/include/astrala/feat_knowledge/`.
One folder provides two features (FeatureSet `astrala_features_knowledge()`): "knowledge" (order 40) and
"knowledgex" (order 113).

- **Contract services.** The "knowledge" install calls `svc.set_embeddings(EmbeddingsService)` and
  `svc.set_knowledge(KnowledgeStore)`. It also calls `svc.provide<feat_knowledge::KnowledgeStore>()`,
  `provide<EmbeddingsService>()` and `provide<WatchState>()`, one each per Services instance.
- **`app::Knowledge::search(defs, query, top_k, mode, stop)`** (the agent's `_retrieve`):
  - Searches each base in `defs` with its own settings, including its own top_k (as Python does).
  - Returns `{"results":[...], "notices":[...]}`. Every result carries `"kb": <base name>`. Results are not
    sorted or cut: the caller sorts by score and keeps `min(limit, 10)`.
  - A base that fails adds `"Knowledge search failed for <name>: <PyError>: <msg>"` to `notices`.
  - `mode` is "auto" or one of "hybrid", "dense", "bm25". An empty `defs` returns empty lists, never "unavailable".
  - Result keys are Python's: chunk_id, score, text, title, locator, source_id, kind, ref, dense, bm25, doc, url,
    start, end, page, type, tags, date (plus rerank, first_rank, reranker, first_score, parent_chunks when used).
- **`format_context` and `public_sources`** are in `text.hpp`.
- **`app::Embeddings::embed(model_id, texts, kind, stop)`:**
  - Model ids are `builtin::<repo>` (in-process BERT on Accelerate) or `<provider>::<name>`, which goes through
    `svc.models().embed` and is L2-normalised.
  - `available()` lists the built-in models found under `<models>/embeddings/`.
- **KnowledgeStore extras for WP-06:** `delete_kb`, `copy_kb`, `add_source`, `start_index`, `cancel`, `job`,
  `wait`, `stats`, `sources`, `chat_file_search`, `set_transcriber` (for WP-10 media speech-to-text).
- **Helpers:** `owner_of_kb`, `agent_row`, `set_kb_embedded`, `in_data_folder` (device + inode).
- **Agent tools.** `knowledge_lookup` and `chat_file_search` are registered with `svc.tools().add` in the
  knowledgex startup. If the registry refuses them, this is logged and nothing else fails.
- **Lower-level pieces:**
  - `retrieval.hpp`: BM25, fuse, normalize_kb, filters, IVF, rerank fallback, small-to-big.
  - `bert.hpp`: SafeTensors, WordPieceTokenizer, BertEmbedder.
  - `crawler.hpp`: Crawler, RobotsTxt, normalize_url.
  - `text.hpp`: chunk_text, tokenize, Python lower and isspace semantics.

## What was done

- **Embedder (embeddings.py on Accelerate).**
  - Strict safetensors parser. It refuses: huge or out-of-range header length, non-object JSON, duplicate keys
    (raw scan, escapes too), bad dtype, shape or rank, overflow, overlaps, gaps, trailing bytes, out-of-range
    offsets, invalid UTF-8.
  - WordPiece tokenizer driven by `tokenizer.json`, with Unicode tables generated from CPython 3.14 and the
    `tokenizers` library. The generator is `gen_unicode.py`; its output is data only.
  - BERT encoder with CLS or mean pooling, erf GELU and tanh GELU.
- **Knowledge store, retrieval and knowledgex** (`store.cpp`, `search.cpp`, `retrieval.cpp`, `text.cpp`):
  - sources, indexing jobs on jthreads with cancel, chunking, BM25 / dense / hybrid retrieval, query rewriting
    (through `manager.stream`), reranking, small-to-big, filters, IVF, edits, test sets, chat files, watched
    folders, temp-base maintenance;
  - schema copied verbatim (`schema.sql.inc`); vectors stored as float32 little-endian blobs.
- **Documents and OCR.** Text is extracted in the sandboxed child `astrala-kb-extract` (docs library, Seatbelt,
  no network or writes, 120 s, output cap). Images are OCR'd with Vision in the same child (`ocr_vision.mm`).
- **Crawler (`crawler.cpp`).**
  - Every fetch and every redirect hop goes through netclient: `public_only` in server mode, `local_owner`
    otherwise.
  - Includes robots.txt (port of urllib.robotparser plus Crawl-delay), depth, page, byte and time caps, content
    types, canonical and duplicate handling, and ETag / Last-Modified re-crawls.
- **Routes.** The 8 server.py routes and the 15 knowledgex routes, with Python's texts and status codes. POLICY is
  copied verbatim.

## Tests (`cpp/tests/feat_knowledge/`, 29 tests)

- **Python agreement** (fixtures from `make_fixtures.py`, run under `ASTRALA_DATA=.test-data/cpp-wp08/pydata`):
  - tokenizer: 3 variants × 2,000+ strings (full, truncated to 32, normalised), identical;
  - embedder: two tiny random models (F32 mean, F16 CLS), max |diff| 1.5e-7 against Python;
  - chunking, tokenize, BM25, normalize_kb, tags, dates, types, fallback rerank, fuse, model ids and merges match
    Python's output.
- **Python-built base searched by C++** (80 searches, 392 results): same chunks, same order, same bm25, dense
  scores identical. The only difference is hybrid scores of chunks with tied BM25 scores (7 results; see
  Deviations).
- **C++-built base searched by Python** (`check_cpp_kb.py`): 282 results, 0 problems, 6 tie-order differences.
- **Hostile inputs:**
  - safetensors: 25 named cases, a fixed-seed mutation loop of 20,000, and truncation at every offset;
  - tokenizer.json: hostile cases plus a mutation loop;
  - bad model folders;
  - robots.txt and URL mutation loop.
- **Crawler against a fake site on 18852/18853:**
  - robots.txt, depth, max_bytes, content types, duplicates, extensions, page cap, cancel;
  - links and redirects to 127.0.0.1:18853 are refused and that listener gets 0 hits;
  - 16 SSRF start URLs from p8_ssrf.py are refused.
- **Routes with two accounts (server mode):**
  - all 21 knowledge-base routes, as another builder (with the owner's agent and with their own agent), answer 404;
  - a plain user gets 403 from the policy on builder routes;
  - the owner gets through every route (no 404, no 5xx). This includes an org-visible agent, which others may use
    but not edit, as in Python.
- **Server-file and upload rules:**
  - server-file sources: 403 for builders; admins get 400 for the data folder in any spelling, including through
    symlinks;
  - p8_ssrf.py upload names are reduced to a safe name inside the base's folder; 11 MB gets 413
    "Too large: the limit is 10 MB."; a missing agent_id gets 422;
  - 27 SSRF URL shapes are refused with 400 for non-admins. `http://127.0.0.1:P\@example.com/` is accepted at
    add time, as in Python (urlparse sees example.com), and refused at fetch time.

- **Extraction child under the sanitizers** (`extract_child_test.cpp`):
  - The real `astrala-kb-extract` runs directly with stderr captured on 257 hostile documents:
    - a valid PDF and docx;
    - truncations every 1/24 of each;
    - 80 + 80 fixed-seed PDF and docx mutations, plus 40 HTML mutations;
    - a docx with a 200 MiB zero-entropy entry, a nested docx, a zip that is only an end record;
    - invalid UTF-8 with NUL;
    - a 50 MiB text (refused, not crashed).
  - Any ASan or UBSan report, or any exit other than 0/64/66, fails the test.
  - A test-only stand-in child (`fake_extract/main.cpp`) crashes, floods 70 MiB, hangs, answers garbage or exits 1.
    Each such source ends "error" with Python's "Damaged: The file could not be read (Crash|Limit|Timeout)." and 0
    chunks. The good source next to them is indexed, and the hang is cut at the 3 s test limit.
- **Fetch-time SSRF** (`url_fetch_test.cpp`):
  - 21 parser-confusion shapes from p8_ssrf.py are inserted straight into kb_sources and indexed in server mode,
    including `http://127.0.0.1:P\@example.com/`, userinfo, `#@`, Unicode digits, `%2509`, trailing dot, the
    numeric and IPv6 forms, nip.io and localtest.me.
  - All end "error". The listener on 18854 gets 0 hits, and the netclient test seam records 0 connection attempts.
  - The URL goes unchanged to `netclient::Client::fetch` (store.cpp `load_docs`). There is no second parse.
- **Concurrency** (`concurrency_test.cpp`, run under TSan): the embedder, two index builds, searches of the base
  being rebuilt, watched-folder updates and a crawl run together on one store.
- **WP-05 Library** (`routes_test.cpp`): with the localmodels feature installed, the embedder lists and loads a
  model through `Library`. A pickle named `model.safetensors` is refused with "unsafe".

## Builds

Every build is a full clean rebuild (`--clean-first`, `-j2`) after the core changes, with
`-DASTRALA_ONLY="base;http;db;crypto;proc;netclient;textlib;tls;docs;app;server;feat_providers;feat_providers_parser;feat_localmodels;feat_knowledge"`.
feat_localmodels and its dependencies are now in the list, because the package links WP-05's Library.

| Build | Folder | Options | Warnings | test_feat_knowledge | Sanitizer reports |
|---|---|---|---|---|---|
| Debug | `cpp/build-wp08` | (default) | 0 | 29 tests, 0 failed | n/a |
| ASan/UBSan | `cpp/build-wp08-asan` | `-DASTRALA_SANITIZE=ON` | 0 | 29 tests, 0 failed | 0 |
| Release | `cpp/build-wp08-rel` | `-DCMAKE_BUILD_TYPE=Release` | 0 | 29 tests, 0 failed | n/a |
| TSan | `cpp/build-wp08-tsan` | `-DASTRALA_SANITIZE_THREAD=ON` (`ASTRALA_SANITIZE=OFF`) | 0 | 29 tests, 0 failed | 0 |

The TSan binary links `libclang_rt.tsan_osx_dynamic.dylib`, checked with otool.

## Deviations from Python (documented)

- **Tied BM25 scores** are ranked by row index. Python ranks them in numpy `argpartition` order, which is
  deterministic but not stable. Only the fused hybrid score of tied chunks moves, by at most about 0.005.
- **BM25 float32 last bit.** Python sums query terms in set order, so the last bit of a score can differ.
  Compared within 2e-6.
- **IVF clusters** use my own SplitMix64 seed rather than numpy's `default_rng(0)`. Both are approximate.
- **Built-in embedding models** come from WP-05's `Library` (`scan()` entries of type "embedding", and
  `embedding_path`) whenever the localmodels feature is installed. Without it they come from the
  `<models>/embeddings/` folder scan. Before loading, `feat_localmodels::require_safe_file` checks the one weights
  file that is read (`model.safetensors`); the strict parser then checks its structure. Python's embeddings.py has
  no safety check here, so this is stricter: a pickle under that name is refused with "unsafe".
- **Agents table.** `agent_row`, `owner_of_kb` and `set_kb_embedded` (studio_adapter.cpp) call WP-06's
  `StudioStore` (`find`, `owner_of_kb`, `set_kb_embedded`) when feat_agent is in the build and installed. They
  read and write the `agents` table directly, with Python's semantics, only in a build or Services without it.
- **Extraction failures follow Python's `_index_kb`.** A source whose child crashes, overflows, times out or
  answers garbage gets status "error" with "Damaged: The file could not be read (Crash|Limit|Timeout)." and 0
  chunks. The job still ends "done", and the other sources are indexed. It is never reported as an indexed
  source.
- **Embedder idle sweep** is registered with `SchedulerView::add_sweeper`, as Python's
  `manager.sweepers.append`. A build without the providers package keeps the old 60 s timer using
  `idle_unload_seconds`.
- **NUL in an upload name** is refused with 400 by the core query parser before the route runs.

## Requests for the lead

1. A shared `proc::sanitizer_runtime_rule()`, so each package with a sandboxed child does not repeat the
   sanitizer-build read rule (feat_chats and feat_knowledge both carry one).

The earlier requests are done: StudioStore owner_of_kb/set_kb_embedded/find, SchedulerView rerank and
add_sweeper.

## Changes since the first report (2026-12-09)

1. **ASan/UBSan failures: cause found and fixed.**
   - Cause, reproduced by hand: under `sandbox-exec` the instrumented child died before `main`. The error was
     "dyld: Library not loaded: @rpath/libclang_rt.asan_osx_dynamic.dylib ... (file system sandbox blocked open())".
     The parent saw no output and reported "Damaged: The file could not be read (Crash).", so both tests found no
     chunks.
   - Fix, the feat_chats pattern: `ASTRALA_KB_SANITIZER_RUNTIME` is defined only when `ASTRALA_SANITIZE` or
     `ASTRALA_SANITIZE_THREAD` is on. It adds read access to the compiler's `lib/darwin` folder. Debug and Release
     profiles are unchanged.
2. **Failing child gives a clear error.** The route behaves as Python's `_index_kb`, as described under
   Deviations, and a test pins it. The routes test that found an index with no chunks was seeing exactly this: the
   source was in "error" with the Crash text, not reported as indexed. So the route did not need to fail.
3. **Hostile documents under ASan/UBSan.** See "Extraction child under the sanitizers" above. Also new:
   `KnowledgeOptions::extract_timeout`, for tests only; 0 means the usual 120 s.
4. **TSan really run.** `build-wp08-tsan` now uses `-DASTRALA_SANITIZE_THREAD=ON`, and the new concurrency test
   runs there. Result: 0 reports.
5. **`\@` fetch-time refusal pinned**, together with the other parser-confusion shapes (url_fetch_test.cpp).
   Add-time behaviour is unchanged (Python's).
6. **WP-05 Library and model safety.**
   - The embedder uses `Library` (scan and embedding_path) when the localmodels feature is installed, and
     `require_safe_file` before loading.
   - The strict safetensors parser is kept for the load itself.
   - `feat_localmodels` is now a link dependency.
7. **Studio adapter.** All agents-table access is in `studio_adapter.cpp`. The exact signatures needed are in
   Requests (1).
8. **Local-mode bug found by the Python suite and fixed.**
   - `my_chat` filtered on `user_id = ''` in local mode. Python's `db.get_session(id, uid())` has no owner filter
     when `uid()` is None.
   - Where Python uses `svc.me().id`, the routes now use `ctx.me().id` instead of `ctx.uid()`: the kbx_temp
     owner, chat-file search, the test-set owner and the query user. `/api/kb/{id}/query` passes no user, as
     server.py does.
9. **Python HTTP suites.**
   - Server: `cpp/build-wp08-py`, with auth, chats, providers, localmodels, agent and knowledge. feat_agent
     compiles in this tree.
   - Results:
     - test_knowledgex_server.py: 4/4 passed.
     - test_api.py: `-k kb` selects nothing (22 deselected); the kb test is `test_knowledge_base_end_to_end`, and
       it passes with `-k "knowledge or kb"`.
     - test_ui_knowledgex.py: the KeyError at line 40 was the missing `/api/agents` and is gone. The suite now
       fails only on console 404s for `/api/appx/{badges,lock,nav,prefs}` and
       `/api/studiotest/agents/<id>/environments`. Those routes belong to packages not in this binary, so not mine.
   - No tests/ patch was needed.
10. **Core changes.** All four configurations were fully rebuilt (`--clean-first`) on the changed core.

### Second follow-up (2026-12-09)

1. **Model reranking is implemented.**
   - `"rerank": "model"` with `"rerank_model"`, and the per-query overrides in knowledgex `/query` and the test
     sets, go to `svc.find<feat_providers::SchedulerView>()->rerank(model_id, query, texts, stop)`. That path
     carries rerank.py's limits: 100 documents, 4000 characters each, a 2000-character query. The provider's key
     and address stay in the provider package.
   - On my side, as rerank.rerank does:
     - candidates beyond MAX_DOCS are padded with `min - 1 - i`, keeping their first-stage order;
     - scores are rounded to 4 places and sorted by (-rerank, first_rank);
     - on every error the built-in reranker is used, with Python's note
       "Model reranking failed (<message>); used the built-in reranker.";
     - without the providers package, the error is "Unknown rerank model '<id>'.", as Python without a manager.
   - Test: `rerank_test.cpp` against `rerank_ref.json`, made by `make_rerank_fixture.py` from Python's
     `Knowledge.search` with `rerank.model_scores` replaced by a fake endpoint with known scores. 48 searches
     (16 queries × {fake model top_k 5, fake model top_k 40, unknown model}), 800 results: order, rerank score,
     reranker, first_rank, note, "before" and the "rerank" field all identical to Python. Up to 113 candidates were
     sent, which exercises the MAX_DOCS padding.
   - Removed from the deliberate differences.
2. **Embedder sweep.** It is now `SchedulerView::add_sweeper([weak](double idle) { emb->sweep(idle); })`.
   - The callback takes only the embedder's own lock and never calls the scheduler.
   - The 60 s timer remains only for a build without the providers package.
   - Test: the sweeper is registered once; a sweep with 3600 s keeps a model that was just used, and a sweep with 0
     frees it.
3. **Agents table via StudioStore.** `studio_adapter.cpp` now calls `StudioStore::find`, `owner_of_kb` and
   `set_kb_embedded` whenever feat_agent is in the build (`ASTRALA_KB_WITH_AGENT`) and its feature is installed.
   - The direct table code remains only for builds or Services without it.
   - The helpers now take `app::Services*`, and `KnowledgeStore::services()` was added.
   - Linking: feat_agent already links feat_knowledge, so feat_knowledge does not link back (that would make a
     cycle of static libraries). It uses feat_agent's include directories only. The server links every feature
     library. `test_feat_knowledge` links feat_agent before feat_knowledge, so no archive is listed twice and ld
     gives no warnings.
   - I did not edit feat_agent. During this round its `routes.cpp` failed to compile for a while, after the core
     added `StreamReply::content_type`; it compiled again a few minutes later.
4. **Knowledge tools.** `knowledge_lookup` and `chat_file_search` were already registered through
   `svc.tools().add`, with Python's names, descriptions, schemas, labels, read_only=true and no host flag.
   - Availability: the run's agent has knowledge (lookup); a kbx_temp row for this chat and user exists (chat file).
   - New `agent_tools_test.cpp`, run with the agent feature installed:
     - the adapter's answers equal StudioStore's, and set_kb_embedded is visible through `StudioStore::find`;
     - bob's run with his agent searches only his base, even though alice's base matches the query better;
     - bob's run with alice's chat id gets `available() == false`, and the handler answers "Nothing in the
       attached files matches."; alice's run finds her file.
   - Which agent a run carries is decided by the agent package when the run starts (StudioStore access rules), as
     in Python, where lookup searches `ctx.agent["knowledge"]`.

| Build | Folder | Warnings | test_feat_knowledge | Sanitizer reports |
|---|---|---|---|---|
| Debug | cpp/build-wp08 | 0 | 32 tests, 0 failed | n/a |
| ASan/UBSan | cpp/build-wp08-asan | 0 | 32 tests, 0 failed | 0 |
| Release | cpp/build-wp08-rel | 0 | 32 tests, 0 failed | n/a |
| TSan | cpp/build-wp08-tsan | 0 | 32 tests, 0 failed | 0 |

The ASTRALA_ONLY list for all four builds now also has `feat_agent`. The Python HTTP suites were rerun against
`cpp/build-wp08-py`, which has these changes plus auth, chats, providers, localmodels and agent:
test_knowledgex_server.py passed 4/4, and test_api.py `-k "knowledge or kb"` passed 1/1.

