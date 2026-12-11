# netclient — status

Library `astrala_netclient` (namespace `astrala::netclient`): outbound HTTP(S) over the macOS SDK's libcurl, the SSRF
guard (port of `astrala/netguard.py`), SSE/line parsing for provider streams, resumable downloads, the Hugging Face
cache layout, JSON helpers. Depends on `base` (`result.hpp`; `Json` for `jsonhttp` only), libcurl, CoreFoundation
(IDNA case folding + NFKC), CommonCrypto (`CC_SHA256` used directly; the `crypto` library was not used).

libcurl at test time (printed by `tls_keeps_sni_and_host_while_pinned`): **8.7.1, TLS backend SecureTransport
(MultiSSL with LibreSSL/3.3.6), HTTP/2 available (nghttp2)**.

## Public headers and functions

| Header | What it gives |
|---|---|
| `address.hpp` | `IpAddress` (`to_string()` = Python `str()`, `url_host()`), `parse_ip` (strict, = `ipaddress.ip_address`), `classify` → `AddressClass`, `class_name`, `is_public_ip` (address / text), `unmap_v4` |
| `url.hpp` | `check_url` (= `_check_url`), `normalize_host` (`HostRules::strict` = `_normalize_host`, `lenient` for local mode), `idna_to_ascii`, `punycode_encode` (RFC 3492), `url_join` (= `urljoin`), `host_header`, `encode_target` |
| `guard.hpp` | `Resolver` interface, `SystemResolver` (getaddrinfo), `system_resolver()`, `OwnListeners` (+ process-wide `own_listeners()`), `is_this_machine`, `Origin`/`parse_origin`, `Policy` (`public_only()`, `local_owner()`, `trusted_origins`, `allowed_hosts`, `allowed_ports`, `allowed_methods`, `refuse_link_local`), `resolve_public`, `plan_hop`, `check_peer`, `HopPlan` |
| `client.hpp` | `Client(Policy, ClientOptions)`: `fetch` (buffered, capped) and `stream` (`StreamHandlers{on_head, on_data}`); `Request` (method, url, headers, body or `body_reader` + `body_size`), `Limits` (max_body, truncate_oversize, max_header_bytes, max_redirects, follow_redirects, connect/total timeout, `Stall{min_bytes, window}`), `Response`/`ResponseHead` (`header(name)`, `peer`, `truncated`), `TestSeam` (tests only), `curl_info()` |
| `sse.hpp` | `LineSplitter` (\n, \r\n, \r), `SseParser` (WHATWG event-stream: event/data/id/retry, comments, BOM), `SseDataLines` (openai_compat: each `data:` line, `.strip()`, `[DONE]`) |
| `download.hpp` | `download_file(client, DownloadOptions, stop)` → `DownloadResult`; `sha256_file`, `sha256_hex`, `contained_path`, `make_parent_dirs`, `statvfs_free_space` |
| `hfcache.hpp` | `HfCache(root)`: `download(client, HfFileRequest, stop)`, `try_to_load`, `scan` (read-only); `repo_folder_name`, `is_commit_hash` |
| `jsonhttp.hpp` | `get_json`, `post_json` → `JsonResponse{head, body, raw, parsed}`; `error_text` (= `openai_compat._error_text`) |

### API summary for application builders

```cpp
using namespace astrala::netclient;
// Server mode / non-admin / published agents / update feed (netguard.safe_fetch):
Client guarded(Policy::public_only());
auto r = guarded.fetch({.url = url, .headers = {{"Accept", "text/html"}}}, Limits{.max_body = 3'000'000, .total_timeout = 30s});
// r->status, r->body, r->header("content-type"), r->truncated ; errors: r.error().code in
// blocked | invalid | timeout | stalled | cancelled | limit | io   (message = netguard's wording, safe to show)

// Local owner tools (netguard.open_fetch): private addresses OK, never the app's own listeners.
own_listeners().add("127.0.0.1", 8080);                 // what server.py does at startup (and the LAN listener)
Client local(Policy::local_owner());

// Configured model servers / MCP servers / actions with allow_local: trust exactly that origin.
Policy p = Policy::public_only();  p.trusted_origins.push_back(*parse_origin("http://127.0.0.1:11434"));
p.allowed_ports.push_back(11434);  p.allowed_methods = {"GET", "POST"};

// Streaming chat completion (openai_compat): no total timeout, stall guard, stop token from the chat.
SseDataLines sse;
client.stream({.method = "POST", .url = base + "/v1/chat/completions", .headers = {{"Authorization", "Bearer …"},
               {"Content-Type", "application/json"}}, .body = payload},
              Limits{.total_timeout = 0ms, .stall = {1, 300s}},
              {.on_head = [&](const ResponseHead& h) { status = h.status; return true; },
               .on_data = [&](std::span<const char> c) { return sse.feed({c.data(), c.size()}, on_json_line).value_or(false); }},
              stop_token);
// MCP SSE: SseParser instead of SseDataLines (events with event/data/id).

// Model downloads (hub.py): HF cache layout, resumable, SHA-256 checked, token only to the Hub origin.
HfCache cache(download_root);
auto f = cache.download(client, {.repo_id = "org/name", .filename = "model.safetensors", .revision = "main",
                                 .token = hf_token, .on_progress = cb}, job_stop_token);
auto listing = cache.scan();      // = scan_cache_dir (what Library.scan() reads)
```

## Python netguard rule → C++ test

| Python rule (astrala/netguard.py and callers) | C++ test (cpp/tests/netclient/) |
|---|---|
| `is_public_ip`: public v4/v6, IPv4-mapped and NAT64 of public (test_public_addresses) | `address_test.cpp: public_addresses` |
| `is_public_ip`: loopback, RFC 1918, link-local/metadata, CGNAT, 0/8, broadcast, reserved, multicast, documentation, benchmarking, 192.0.0/24, ::1, ::, fe80, fc00/fd00:ec2::254, ff02, 2001:db8, fec0, every `::ffff:` form, `::127.0.0.1`, NAT64 and 6to4 of private, Teredo, malformed and inet_aton spellings (test_non_public_addresses) | `non_public_addresses` (+ 3fff::/20, 5f00::/16, 100::/64, 64:ff9b:1::/48, 192.88.99/24, leading zeros) |
| brackets, zone id, whitespace (test_is_public_ip_accepts_address_objects_and_brackets) | `is_public_ip_brackets_and_zone` |
| table rows and embedded-IPv4 classification | `classification_table`; Python `str()` forms: `canonical_text_matches_python_str` |
| `resolve_public` ok, case, trailing dot, literals (test_resolve_public_ok) | `resolve_public_ok` |
| ANY private record refuses the name (test_dns_that_resolves_to_private_is_blocked) | `dns_that_resolves_to_private_is_blocked` |
| bad/private/numeric hosts never reach DNS: decimal/octal/hex/short IPv4, localhost + suffixes, empty, spaces, `..`, `-x`, >253, `:port`, userinfo, path, zone, half brackets (test_bad_or_private_hosts_never_reach_dns) | `bad_or_private_hosts_never_reach_dns` (+ fullwidth digits, U+3002 dots, `localhost.`, `.home.arpa`, invalid UTF-8, control bytes) |
| unresolvable / empty answer (test_unresolvable_host) | `unresolvable_host` |
| real resolver shape (test_real_resolver_shape) | `real_resolver_shape` |
| IDNA via the `idna` codec | `punycode_rfc3492_vectors`, `idna_matches_python_codec` |
| `_check_url` refusals before any connection: schemes, credentials (`user@`, `a@b`), ports, private literals, numeric forms, control chars, backslash, no host, empty, port range, broken brackets (test_fetch_refuses_before_any_connection) | `url_checks_match_netguard` (static), `fetch_refuses_before_any_connection` (through the client; server sees 0 connections) |
| connect to the checked IP, Host + SNI of the real name, path/query verbatim, UA, resolved once (test_fetch_pins_the_resolved_address) | `fetch_pins_the_resolved_address`; TLS SNI + certificate name: `tls_keeps_sni_and_host_while_pinned` |
| Host with non-default port, IPv6, literal (test_fetch_host_header_carries_non_default_port_and_ipv6) | `fetch_host_header_carries_non_default_port_and_ipv6` |
| DNS to private refused before connecting (test_fetch_blocks_dns_to_private) | `fetch_blocks_dns_to_private` |
| redirect to metadata/loopback/private/`//localhost`/numeric/file/ftp/port/credentials refused, only the first hop contacted (test_redirect_to_private_or_forbidden_is_blocked, test_findings test_knowledge_url_redirect_to_loopback_is_refused) | `redirect_to_private_or_forbidden_is_blocked` (+ control char in Location) |
| every hop re-resolved and re-checked; credentials kept same-origin, dropped cross-origin (test_redirects_are_followed_and_rechecked) | `redirects_are_followed_and_rechecked` |
| redirect limit, max_redirects=0 (test_redirect_limit) | `redirect_limit`, `endless_redirect_while_streaming` |
| POST→GET on 303 (and 301/302), Content-Type dropped (test_post_becomes_get_on_303) | `post_becomes_get_on_303`, `post_307_keeps_method_and_body` |
| body cut at max_bytes while streaming, x-astrala-truncated, on_oversize=error (test_size_cap_while_streaming) | `size_cap_while_streaming` |
| methods GET/HEAD/POST only, CR/LF/NUL in header values, caller cannot set Host/Connection, HEAD has no body (test_methods_headers_and_head) | `methods_headers_and_head` |
| `accept-encoding: identity` whatever the caller asks (test_findings test_safe_fetch_asks_for_uncompressed_bodies) | `methods_headers_and_head` |
| network errors → "could not be reached"; slow DNS → "timed out" (test_network_errors_and_timeouts_become_blocked) | `network_errors_and_timeouts` |
| `addrs[:3]` tried in order | `tries_up_to_three_addresses` |
| environment proxies ignored (test_environment_proxies_are_ignored) | `environment_proxies_are_ignored` |
| DNS rebinding cannot swap the address | `rebinding_cannot_swap_the_address` (plus the socket-open check of the real peer address in `client.cpp`) |
| `is_own_listener`: every spelling of this machine, other ports, LAN address, names resolving to it, unregister (test_round5_web WEB5-1) | `own_listener_knows_every_spelling_of_this_machine`, `this_machine_by_interface_address` |
| local mode reaches private servers but never the app's own listeners, also through redirects; link-local refused for the browser rule; server mode refuses too (test_round5_web web_fetch_refuses_the_apps_own_api, test_round5_exec EXEC-2) | `local_mode_reaches_private_but_never_own_listeners` |
| actions `allow_local` for the configured origin only; engines host allow-list (test_engines) | `trusted_origin_and_allow_list` |
| test seam (`_transport_factory`) cannot reach anything but loopback | `test_seam_must_stay_on_loopback` |

Tests not ported because they test callers (knowledge, crawler, browser tool, actions, mcpx browser, isolation): the
guard decisions they rely on are the rows above; their own logic belongs to those libraries.

## Tests

`cpp/tests/netclient/`: `address_test.cpp`, `fetch_test.cpp`, `stream_test.cpp`, `tls_test.cpp`, `download_test.cpp`,
`hfcache_test.cpp`, `jsonhttp_test.cpp`, `support.hpp` (fake DNS, raw-socket loopback server, connection seam, child
processes), `fake_hub.py` (loopback file host + fake Hub, Range/If-Range, throttling, request log), `tls_server.py`,
`hf_interop.py` (huggingface_hub side). Ports used: 18150–18199 on 127.0.0.1 only. No request leaves the machine.

- **68 tests, 0 failed** in all three configurations: default (RelWithDebInfo), `-DASTRALA_SANITIZE=ON`
  (ASan+UBSan), Release. Zero warnings.
- **ThreadSanitizer**: one full run of all 68 tests (`-fsanitize=thread`, build folder `cpp/build-netclient-tsan`):
  no reports. Covers 8 threads × 20 requests on one shared `Client`, two concurrent `download_file` of one file,
  two concurrent `HfCache::download` of one blob, cancellation from another thread.
- **Mutation loops**: 20 000 mutated SSE streams through `SseParser` + `SseDataLines` (random chunking); 1 500 mutated
  raw HTTP responses (status lines, headers, chunked bodies, 100-continue, folded headers, redirects, SSE) served by
  a raw socket server to `fetch` and `stream` (630 answered, 870 errors, no crash) — run under ASan/UBSan too.
- Hostile servers: truncated chunked body, wrong Content-Length, bad chunk size, non-HTTP, empty reply, 100 KB of
  headers, a 300 KB header line, 300 header lines, slowloris (1 byte / 50 ms) cut by the stall rule and by the total
  timeout, stalled body (0 bytes/s) aborted in 300–1500 ms, endless redirect with large bodies.
- **Cancellation latency** measured: 54–111 µs from `request_stop()` to return (stop callback wakes `curl_multi_poll`).
- Downloads: resume after **kill -9** of the server mid-file (Range + If-Range in the server log, same bytes), partial
  kept after a cancelled run and resumed later (`resumed_bytes`), corrupted partial → `checksum` and deleted, partial
  larger than the expected size → restart, **ETag change** between attempts → 200 → restart (no stitched file),
  disk full through the hook (before the request when the size is known), stall → automatic retry, cancel < 400 ms
  with partial kept, writes outside the root / through a symlinked folder / onto a planted symlink partial refused,
  HTTP 404 not retried.
- Hugging Face cache, both directions with huggingface_hub 2.6 (offline for reading): cache written by C++ from the
  fake Hub (LFS redirect to a different CDN origin, small git-sha1 files, nested paths, refs/main, `.locks`) equals
  `scan_cache_dir` line for line and `try_to_load_from_cache` finds the files; cache written by `hf_hub_download`
  from the fake Hub is read by `HfCache::scan` identically, and `HfCache::download` does not fetch it again; gated
  repo: token sent to the Hub, never to the CDN (the fake CDN refuses requests with Authorization).
- **Real cache read-only** (`~/.cache/huggingface/hub`): 32 repos, 173 blobs, 198.1 GB, 3 skipped (corrupted) folders;
  C++ and Python listings identical (238 lines); the folder's mtime is unchanged. Note: this huggingface_hub reports
  the FIRST symlink hop as the blob (blobs here point on into a shared `hub/blobs/<xx>/` store); `scan` does the same.

## Limits and constants

`kMaxUrlLength` 8192, `kMaxHostLength` 253, label 63, `kMaxAddressesPerHost` 64, `kAddressesTried` 3,
`kDefaultMaxBody` 2 MiB, `kDefaultMaxHeaderBytes` 64 KiB, `kMaxHeaderCount` 256, `kMaxRequestHeaderBytes` 64 KiB,
`kDefaultMaxRedirects` 5 (ceiling 20), default timeouts connect 10 s / total 15 s (netguard), stall off by default
(downloads: 1024 bytes per 20 s), poll slice 50 ms, `kMaxLineBytes` 4 MiB, `kMaxEventBytes` 16 MiB, downloads 5
attempts (ceiling 20), backoff 0.5 s doubling to 8 s, speed window 5 s, HEAD timeout to the Hub 10 s, repo id part
96, revision 256, error bodies 500 bytes.

## Behaviour notes and deviations from Python (all deliberate, all stricter or equal)

- Credentials in URLs are refused in every mode (Python's open_fetch let httpx send them).
- Bracketed IPvFuture hosts (`http://[v1.x]/`) are "not a valid URL" (Python accepted and then resolved `v1.x`).
- In local mode a numeric host form (`127.1`, `2130706433`) is replaced by the address it resolves to (Host header too).
- TLS: HTTP/2 over TLS is allowed (libcurl default; Python used HTTP/1.1). Verification is always on; the only seam is
  `TestSeam::ca_file`, honoured only when `TestSeam::connect_override` maps the connection to loopback.
- `SystemResolver` cannot interrupt `getaddrinfo`; a stop or deadline is honoured when it returns.
- `LineSplitter` splits at \n, \r\n, \r only (httpx also splits at U+2028 etc., which can appear raw in JSON).
- `error_text` shows a dict as compact JSON where Python prints `str(dict)`.
- Resume additionally requires a strong ETag (sent as If-Range) or an expected SHA-256; otherwise a partial restarts.

## Not implemented

- Proxies (none from the environment, none configurable): a proxy would defeat address pinning.
- Connection reuse / pooling: one easy handle and one multi handle per request attempt.
- `.no_exist` markers of the HF cache (`try_to_load` returns nullopt instead of `_CACHED_NO_EXIST`), Xet downloads,
  `local_dir` downloads (hub.py uses them for embeddings), deleting cache entries.
- `Library.scan()` itself (it needs the store and classifier); compared against `scan_cache_dir`, which it reads.

## Requests for the lead

- None for shared files. `cpp/src/netclient/CMakeLists.txt` adds `target_compile_definitions(test_netclient PRIVATE
  ASTRALA_REPO_ROOT=…)` for the test helpers (python path, scratch folder `.test-data/cpp-netclient/`).
- The TLS test runs `/usr/bin/openssl` (system LibreSSL) to make a throwaway CA in the scratch folder; the HF tests run
  `.venv/bin/python -I` with huggingface_hub (offline for reading, loopback fake Hub for downloading).
- Contract suggestion: a secret-string type in `base` (wiped on destruction) would let `HfFileRequest::token` and header
  values be wiped by type instead of by hand (`memset_s` in hfcache.cpp today).

## Files

`cpp/include/astrala/netclient/{address,url,guard,client,sse,download,hfcache,jsonhttp}.hpp`,
`cpp/src/netclient/{address,url,guard,client,sse,download,hfcache,jsonhttp}.cpp`, `cpp/src/netclient/CMakeLists.txt`,
`cpp/tests/netclient/{main,address_test,fetch_test,stream_test,tls_test,download_test,hfcache_test,jsonhttp_test}.cpp`,
`cpp/tests/netclient/support.hpp`, `cpp/tests/netclient/{fake_hub,tls_server,hf_interop}.py`, this file.
