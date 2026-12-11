# http — status

The HTTP/1.1 server library (`astrala_http`, namespace `astrala::http`). It replaces uvicorn/FastAPI/Starlette's
HTTP layer. Depends on `base` (only `json_helpers.cpp` uses `Json`) and zlib.

## Build and test results

| Build | Command | Result |
|---|---|---|
| default (RelWithDebInfo) | `cmake -S cpp -B cpp/build-http -DASTRALA_ONLY="base;http"` | 0 warnings; `test_http` 60 tests, 0 failed checks |
| ASan + UBSan | `-DASTRALA_SANITIZE=ON` in `cpp/build-http-asan` | 0 warnings; 60 tests, 0 failed checks |
| Release | `-DCMAKE_BUILD_TYPE=Release` in `cpp/build-http-rel` | 0 warnings; 60 tests, 0 failed checks |
| ThreadSanitizer (once) | `cpp/build-http-tsan`, `-DCMAKE_CXX_FLAGS=-fsanitize=thread` | the 26 live-server tests and the queue test: 0 TSan reports |

Each ctest run takes about 13 s.

Mutation loops (fixed-seed xorshift, they also run in the ASan build):
- parser: 20,000 iterations. Each one runs the request-head parser, `normalize_path`, `parse_query` and the chunked decoder (fed in random splits).
- multipart: 20,000 iterations, fed in random splits, plus boundary parsing.
- live server: 1,500 mutated raw requests on new connections. Every request either got a well-formed `HTTP/1.1` status line or was closed. The server still answered afterwards.

The parser and multipart tests also cut every input at each byte offset.

Interop with real clients (against `http_interop_server`, Release build):
- **`/usr/bin/curl`**:
  - GET, HEAD and an HTTP/1.0 request.
  - Static files: 200 with ETag, `nosniff` and `Cache-Control: no-cache`. A `-r 0-9` range gave 206 with `Content-Range`; an unsatisfiable range gave 416; `If-None-Match` gave 304.
  - SSE read with `-N`; the bytes were as expected.
  - Traversal: `/static/../server.py` with and without `--path-as-is` gave 404. So did a dotfile.
  - Multipart upload with `-F` (a field plus a file), a 5 MB chunked upload, `Expect: 100-continue` with a body, and a 405 with `Allow`.
- **Python `http.client`** (`.venv/bin/python -I`):
  - A chunked upload with `encode_chunked` (200 chunks, 1,930,500 bytes, counted exactly).
  - Keep-alive reuse.
  - SSE read line by line: first event after about 0.1 ms, full stream parsed.

Rough benchmark (`http_bench` against `http_interop_server`, Release, loopback, same machine; client and server share the CPU):

| Measurement | Result |
|---|---|
| `GET /json` keep-alive, 1 connection | about 61,000 requests/s |
| `GET /json` keep-alive, 4 connections | about 105,000 requests/s |
| `GET /json` keep-alive, 16 connections | about 128,000 requests/s |
| SSE time to first event (connect + request + first `data:` line) | median 0.10 ms, max 0.21 ms over 50 runs |

## Public headers and API (what application builders use)

`#include "astrala/http/http.hpp"` brings in all of the below. `json_helpers.hpp` is separate.

- **`server.hpp`**
  - `ServerOptions`: `host`, `port`, `listeners` (a vector of `ListenerOptions{host, port, tag, is_tls, stream_factory}`), `backlog`, `max_connections`, `limits`, `timeouts`, `shutdown_grace`, `gzip`, `on_internal_error`.
  - `Server(shared_ptr<const Router>, ServerOptions)`, plus:
    - `start()`
    - `port(i)`
    - `serve_stream(unique_ptr<ByteStream>, peer_addr, peer_port, tag, is_tls)`
    - `stop(grace)` / `stop()`
    - `active_connections()`
  - `StreamFactory = function<Result<unique_ptr<ByteStream>>(int fd)>` is the TLS hook.
- **`router.hpp`**
  - `Router`:
    - Routes: `add(methods, pattern, handler, RouteOptions{tag, body_limit})` and `get`/`post`/`put`/`patch`/`del`/`options`.
    - Middleware and errors: `use(Middleware)`, `set_error_renderer`.
    - Settings: `set_match_order(MatchOrder::literal_first | registration)`, `set_redirect_slashes`, `set_auto_options`, `set_default_body_limit`.
    - Transactions and listing: `checkpoint()` / `rollback(cp)`, `remove_tag(tag)`, `routes()` (method list, pattern, tag, body limit, in registration order).
    - Dispatch: `match()`, `handle(Request&)`, `error_response()`.
  - Types: `Handler = function<Result<Response>(Request&)>`, `Middleware = function<Result<Response>(Request&, const Next&)>`.
- **`request.hpp`**
  - `Request` accessors:
    - Path and target: `method`, `path` (normal form), `raw_target`, `raw_path`, `raw_query`, `http_minor`.
    - Headers and query: `headers()` (case-insensitive, multi-value; raw `Cookie` headers included), `header()`, `query()` / `query_param()` / `query_params()`.
    - Cookies: `cookies()` / `cookie()`.
    - Connection and routing: `remote_address` / `remote_port` (always the socket peer), `listener_tag()`, `is_tls()`, `path_param()`, `route()`.
  - Body:
    - `has_body`, `chunked`, `content_length`.
    - `body_limit` / `set_body_limit`.
    - `body()` reads the whole body once (413 over the limit); `read_body(span)` streams it.
    - `body_finished`.
  - Other:
    - `context()` / `context_as<T>()`.
    - `Request::synthetic(method, target, headers, body)` for tests.
- **`response.hpp`**
  - `Response` factories: `text`, `html`, `json_text`, `detail(status, msg)` (gives `{"detail": msg}`), `redirect`, `stream(producer, ctype)`, `sse(producer)`, `upgrade(protocol, handler)`, `file(FileBody, ctype)`.
  - `Response` methods:
    - Headers: `header` / `add_header` / `try_header` (validated; an invalid one poisons the response, which becomes a 500), `remove_header`.
    - Cookies and body: `set_cookie`, `set_body`.
    - Stream and upgrade access: `producer()` (middleware can wrap it), `upgrade_handler()`.
    - Flags: `close_connection`, `no_compression`, `valid` / `why`.
  - `StreamWriter`: `write` (blocks, which gives back-pressure), `client_connected`, `stop_requested`, `wait(d)`.
  - SSE: `sse_data`, `sse_event`, `sse_message`, `sse_comment`, and the `Sse` wrapper.
  - `reason_phrase`.
- **`stream_queue.hpp`**: `StreamQueue::create(max_items, max_bytes)`, `push(piece, timeout)`, `close()`, `consumer_gone()`, and `StreamQueue::producer(queue, keepalive, keepalive_text)`.
- **`multipart.hpp`**:
  - `multipart_boundary(ctype)`.
  - The push parser `MultipartParser{feed, finish}` with `Events{begin, data, end}`.
  - `read_form(Request&, FormOptions{limits, temp_dir, max_memory_file_bytes, sink_factory})` returns a `Form{fields, files}`.
  - `UploadedFile{field, filename, content_type, size, data | TempFile file | sink}`.
  - `TempFile` deletes its file when destroyed.
  - `FileSink` is the interface for custom sinks.
- **`cookies.hpp`**: `parse_cookie_header`, `SetCookie`, `format_set_cookie`, `deletion_cookie`.
- **`static_files.hpp`**: `content_type_for`, `serve_file(req, path, ctype, FileOptions)`, `serve_fd`, `StaticFiles::open(root, StaticOptions)`, `StaticFiles::serve(req, rel)`, `mount_static(router, "/static", files)`.
- **`parser.hpp`** (low level, also used by the tests): `parse_request_head`, `normalize_path`, `percent_decode`, `parse_query`, `ChunkedDecoder`, `utf8_replace_invalid`, `is_valid_utf8`, `http_date`, `http_date_now`, `parse_http_date`, `json_quote`.
- **`headers.hpp`**: `Headers`, `iequals`, `is_token`, `is_field_value`.
- **`limits.hpp`**: `Limits`, `Timeouts`, and the named constants.
- **`fd.hpp`**: `Fd`, an owning file descriptor.
- **`json_helpers.hpp`**: `json_response(const Json&, status)` and `json_body(Request&)` (invalid JSON gives 422, over the limit gives 413).

### How to

```cpp
auto r = std::make_shared<http::Router>();
// a route
(void)r->get("/api/items/{id}", [](http::Request& q) -> Result<http::Response> {
    return http::Response::json_text(std::format(R"({{"id":{}}})", http::json_quote(q.path_param("id"))));
}, {.tag = "user"});
// a streaming (SSE) handler fed by another thread
(void)r->post("/api/chat", [](http::Request& q) -> Result<http::Response> {
    auto queue = http::StreamQueue::create();
    start_run_in_background(queue);          // pushes sse_data(...) pieces, then queue->close(); push fails "closed" if the client left
    return http::Response::sse(http::StreamQueue::producer(queue, std::chrono::seconds(15)));
});
// or write directly: Response::sse([](http::StreamWriter& w) -> Status { http::Sse s(w); ...; return s.data("[DONE]"); })
// a multipart upload streamed to temp files
(void)r->post("/api/upload", [](http::Request& q) -> Result<http::Response> {
    auto form = http::read_form(q, {.temp_dir = scratch_dir});
    if (!form) return std::unexpected(form.error());      // 400 / 413
    const http::UploadedFile* f = form->file("file");     // f->file.path() on disk, deleted with the form
    ...
}, {.body_limit = 512ull << 20});
// middleware (first added = outermost; runs before the body is read, for 404/405 too)
r->use([](http::Request& q, const http::Next& next) -> Result<http::Response> {
    if (q.content_length().value_or(0) > cap_for(q)) return http::Response::detail(413, "Request body too large.");
    q.set_body_limit(cap_for(q));                         // also caps chunked bodies
    auto resp = next(q);
    if (resp) resp->header("X-Content-Type-Options", "nosniff");
    return resp;
});
// upgrade (WebSocket): the handler gets the connection as a ByteStream; bytes read past the head come first
(void)r->get("/ws", [](http::Request& q) -> Result<http::Response> {
    auto ok = ws::accept_upgrade(...);
    return http::Response::upgrade("websocket", [](ByteStream& s) { ws::Connection c(s); ... }).header("Sec-WebSocket-Accept", key);
});
http::Server srv(r, {.listeners = {{"127.0.0.1", 8080, "main"}, {"0.0.0.0", 8790, "lan"}}});
if (auto st = srv.start(); !st) ...;
srv.stop();   // graceful
```

## What matches which Python module

- **Middleware stack and responses**: `server.py`.
  - The guard's position (outermost) is a decision for the application. Here middleware sees the request before any body byte is read and can short-circuit.
  - The `_stream()` / `sse()` bytes are matched: `data: {json}\n\n`, `Content-Type: text/event-stream; charset=utf-8`, `Cache-Control: no-cache`, `X-Accel-Buffering: no`.
  - `event:` lines as in `astrala/api_responses.py` / `api_anthropic.py`; `: ping` / `: keep-alive` comments as in `publish.py`, `features/engines.py` and `features/runs.py`.
- **Default error bodies**: Starlette/FastAPI shapes. 404 gives `{"detail":"Not Found"}`; 405 gives `{"detail":"Method Not Allowed"}` plus `Allow`; 500 gives `{"detail":"Internal Server Error"}` with nothing leaked. `Error.status` 400–599 is rendered with its message. `set_error_renderer` gives the app `_deny`'s `{"error","detail"}` shape and HTML pages.
- **Set-Cookie**: byte for byte as Starlette's `set_cookie` / `delete_cookie`, checked against the real output. Example: `__Host-astrala_session=abc; HttpOnly; Max-Age=600; Path=/; SameSite=lax; Secure`. This is what `astrala/auth/service.py` `_set_cookie` / `_clear_cookie` produce.
- **Cookie parsing**: last value wins, as `starlette.requests.cookie_parser`.
- **Query parsing**: `parse_qsl(keep_blank_values=True)` (lenient escapes, U+FFFD for bad UTF-8). `query_param` returns the last value, as Starlette does.
- **Routing**: `{name}`, `{name:int}` and `{name:path}` as Starlette's converters; HEAD on GET routes; `redirect_slashes` with 307. The Location is relative, where Starlette's is absolute built from Host; relative is safer.
- **Multipart limits**: as Starlette's `formparsers.py` (1000 fields, 1000 files, 1 MiB per field, same messages).
- **Body limits**: `security.BodyLimitMiddleware` semantics. Content-Length over the cap is refused before reading; chunked bodies are counted; 413 comes with `Connection: close`. The app supplies the `{"error","detail"}` body through the renderer.
- **Upgrades**: an upgrade request that no handler claims gets **403**, as uvicorn + Starlette answer (`docs/status/ws.md` row 1). `lanserve.py`'s gate needs `raw_target()` and `raw_path()`, which exist.

## Path normal form (what the router and handlers see)

- **Target form**: origin-form only. Absolute-form gets 400; `*` is allowed only for OPTIONS and routes to `*`, giving 404.
- **Decoding**: each segment is percent-decoded on its own; invalid escapes give 400.
- **Refused segments (400)**: a decoded segment containing NUL or another control character, or invalid UTF-8.
- **Encoded separators (since 2026-12-09)**: a segment that decodes to `/` or `\` (`%2F`, `%5C`, or a literal backslash) is no longer refused. Those bytes stay encoded as `%2F` / `%5C` in `path()` and the request is flagged (`path_has_encoded_separator()`); a flagged request never matches a route. See "Changes since the first report".
- **Dot segments and `//`**: `//` and `.` are dropped. `..` (also `%2e%2e`) removes the previous segment; going above the root gives 400.
- **Trailing slash**: kept. `/a/.` becomes `/a/`.
- **Examples**:
  - `/static/css/..//index.html` becomes `/static/index.html`; the app's guard then sees the same path Python's `normpath` gives.
  - `/static/../server.py` becomes `/server.py`, which is a 404.

## Parser rules and limits (named constants in `limits.hpp`, configurable through `Limits` / `Timeouts`)

| Limit | Value | Response when exceeded |
|---|---|---|
| Request line | 8 KiB | 414 |
| Header line | 8 KiB | 431 |
| Header count | 100 | 431 |
| Whole head | 64 KiB | 431 |
| Method length | 20 | 400 |
| Query parameters | 256 | 400 |
| Path segments | 128 | 414 |
| Body | 16 MiB default per route (`RouteOptions::body_limit`, `Request::set_body_limit`) | 413 |
| Unread body drained to keep a connection | 64 KiB | more closes the connection |
| Trailers | 8 KiB, 100 fields | |
| Leading empty lines | 4 | |
| Cookies | 100 | |
| Connections | 512 (`max_connections`); above it 503 and close | |
| Requests per connection | 10,000 | |

| Timeout | Value |
|---|---|
| Header, the whole head (slow-loris) | 10 s; then 408 and close |
| Idle keep-alive | 5 s (as uvicorn's `timeout_keep_alive`) |
| Body read | 30 s |
| Write | 30 s |
| Shutdown grace | 5 s |
| Lingering close | 500 ms |

Requests refused as smuggling or malformed:
- CL+TE together.
- Duplicate or comma-listed CL; a CL that is not digits only or overflows.
- TE other than exactly `chunked` (501); TE in HTTP/1.0.
- Whitespace before `:`, obs-fold, bare LF or CR, control characters in values, a missing or duplicate Host on 1.1, a non-token header name.
- A version other than 1.0/1.1: 505 for `HTTP/d.d`, otherwise 400.
- `#` in the target.
- `Expect` other than `100-continue`: 417.

Chunked bodies:
- The size is hex only: no whitespace, at most 16 digits, overflow checked.
- A chunk larger than the remaining limit gives 413 before its data arrives.
- Extensions are validated and ignored; trailers are validated, limited and ignored.

After any framing error the connection closes, so a smuggled second request is never read.

Keep-alive and pipelining are handled sequentially: the read-ahead buffer is reused and responses come in order.

`100 Continue` is sent the first time the handler reads the body, unless Content-Length already exceeds the limit. A handler that never reads means no 100 and the connection closes.

## Other behaviour

- **Responses**:
  - A `Date` header always; `Content-Length` for buffered and file bodies.
  - Chunked for streams on 1.1; on 1.0 the connection close ends the body.
  - `Connection: close` when closing, `Connection: keep-alive` for 1.0 keep-alive.
  - HEAD gets the same headers and no body; a stream producer does not run for HEAD.
  - 1xx, 204 and 304 have no body. No `Server` header.
- **Header validation**: a value with CR/LF/NUL/controls, a non-token name, or a framing header set by a handler poisons the response. The server then sends 500 and reports through `on_internal_error`.
- **Client disconnect during a stream**: `write` fails ("closed"), `client_connected()` peeks the socket, and `wait(d)` returns false at once. Measured: the test stream stopped about 0 ms after the client closed.
- **Graceful stop**:
  1. Stop accepting.
  2. Idle keep-alive connections close at once, through a wake pipe that stays readable.
  3. Active requests and streams continue; `stop_requested()` is true and no keep-alive follows.
  4. At the deadline, `shutdown(SHUT_RDWR)` on whatever remains, then every thread is joined.
  - Tested: a stream that honours stop finished cleanly with the final chunk in under 1.5 s; a stubborn stream was cut at a 300 ms deadline.
- **Lingering close**: FIN, then the server reads for up to 500 ms or 256 KiB before `close()`, so an error response is not lost to an RST.
- **Static files**:
  - Fixed type map: js, mjs, css, html, svg, woff2, woff, json, png, webp, wasm, map, txt, ico, webmanifest.
  - `nosniff`; `Cache-Control: no-cache` by default (the app sets `immutable` for `/static/vendor/`).
  - ETag is `"<mtime-ns hex>-<size hex>"` (Starlette uses an md5 of the same data; the value only has to be stable). `Last-Modified` is sent.
  - Conditionals: `If-None-Match` (weak comparison, `*`), `If-Modified-Since` and `If-Range`.
  - Ranges: one `bytes=` range gives 206; an unsatisfiable one gives 416 with `bytes */N`; several or malformed ranges give the full 200.
  - No directory listings and no dotfile segments.
  - Real-path containment: a symlink leading outside the root gives 404; a symlink inside the root is fine. The file is opened with `O_NOFOLLOW`, and `sendfile` is used.
- **gzip** (`ServerOptions::gzip`, through zlib):
  - Buffered bodies of 1 KiB or more and streams, when the client sends `Accept-Encoding: gzip` and the type is compressible.
  - Never SSE (`Response::sse` sets `no_compression`), never files, never responses that already set `Content-Encoding`.

## Coordinator's requests (ARCHITECTURE.md section 16 and the `ws` report)

1. **Several listeners, each with a tag handlers can read: done.** `ServerOptions::listeners`, `Request::listener_tag()`, `Server::port(i)`. Tested with "main" plus "lan" on IPv4, and on IPv6 `::1`.
2. **Router: done.**
   - Literal segments now match before parameters: `MatchOrder::literal_first` is the default. Registration order breaks ties, and `MatchOrder::registration` restores Starlette's rule.
   - HEAD for GET routes: already there.
   - `{name:path}`: already there.
   - Removing a failed feature's routes: `checkpoint()` / `rollback()` and `remove_tag()`.
3. **Hook before the body is read, and the raw Cookie header: already there.** Middleware runs after the head is parsed and before any body byte is read (the body is read lazily). It can inspect `content_length()`, call `set_body_limit()`, or short-circuit. Raw `Cookie` headers are available through `headers().get_all("cookie")`.
4. **Streaming from a bounded queue filled by another thread: done.**
   - `StreamQueue`: a bounded push that blocks while full (back-pressure) with a timeout.
   - The connection thread pulls, sends keep-alive comments, checks the client every 100 ms, and makes `push` fail with "closed" once the client has gone.
   - Tested end to end with a disconnecting client.
5. **WebSocket hand-off: done.**
   - Already there: `Response::upgrade` passes the connection as a `ByteStream`, and bytes read past the head are delivered first by `read()` (tested).
   - New: an upgrade request (`Connection: upgrade` plus `Upgrade`) that no handler claims gets 403 and close (tested).
   - HTTP/1.0 upgrades get 400.
6. **Never interpret X-Forwarded-* or Forwarded: already there, now stated in the header and tested.** `remote_address()` is the socket peer; the scheme comes from the listener's `is_tls`; the raw headers are in `headers()`.
7. **TLS as a ByteStream: done.**
   - `ListenerOptions::stream_factory` wraps each accepted socket on its own connection thread, before the parser sees a byte.
   - `Server::serve_stream(...)` serves an already-accepted stream; it counts against the cap and is shut down by `stop()`.
   - Every read and write goes through `ByteStream::set_timeouts`. Reads run in slices of at most 200 ms so that a stop is noticed.
   - File bodies use `pread` plus `write`.
   - On a stream without a raw socket, a disconnect is noticed on the next write.
   - Tested with an XOR stand-in stream: through a factory listener (keep-alive, SSE, idle timeout, prompt stop) and through `serve_stream` over a socketpair (a 300 KB upload).

## Not implemented / deviations (deliberate)

- **Absolute-form targets**: refused with 400 rather than accepted (we are not a proxy; this is also what `lanserve.py` requires). `OPTIONS *` reaches the router as path `*` and gets 404.
- **Several byte ranges** (`multipart/byteranges`): not implemented; the full file is served with 200, which the RFC allows.
- **Dates**: only IMF-fixdate is parsed for `If-Modified-Since` / `If-Range`. The obsolete RFC 850 and asctime formats count as invalid and the header is ignored.
- **Multipart `filename*` (RFC 5987)**: ignored, as RFC 7578 requires; `filename=` is used.
- **Static files without an extension** (`static/vendor/*/LICENSE`, `VERSION`) are not served. Python serves them as text/plain.
- **`.map`** is served as `application/json`; Python's mimetypes has no entry, so Starlette uses text/plain.
- **gzip on file responses**: not done. Starlette's GZipMiddleware compresses static files; here files go out uncompressed through `sendfile`.
- **`Request::json()`** is the free function `json_body(Request&)`, so the core has no Json dependency.
- **`ServerOptions::port = 0`**: implemented (`port()` reports the bound port) but not tested live, because tests may only use 18100–18149.
- **Stack size**: one `std::jthread` per connection uses the default macOS secondary-thread stack (512 KiB). The parser keeps large buffers on the heap.
- **Stream (TLS) backend**: a client that disconnects silently is detected on the next write, not by peeking, because there is no raw socket to peek.

## Files

- **Headers**: `cpp/include/astrala/http/` — `http.hpp`, `limits.hpp`, `headers.hpp`, `parser.hpp`, `request.hpp`, `response.hpp`, `router.hpp`, `server.hpp`, `cookies.hpp`, `multipart.hpp`, `static_files.hpp`, `stream_queue.hpp`, `fd.hpp`, `json_helpers.hpp`.
- **Sources**: `cpp/src/http/` — `CMakeLists.txt`, `headers.cpp`, `parser.cpp`, `request.cpp`, `cookies.cpp`, `response.cpp`, `router.cpp`, `connection.hpp`, `connection.cpp`, `server.cpp`, `gzip.hpp`, `gzip.cpp`, `multipart.cpp`, `static_files.cpp`, `stream_queue.cpp`, `json_helpers.cpp`.
- **Tests**: `cpp/tests/http/` — `main.cpp`, `client.hpp`, `parser_test.cpp`, `router_test.cpp`, `server_test.cpp`, `multipart_test.cpp`, `static_test.cpp`, `json_test.cpp`.
- **Manual tools** (not run by ctest): `cpp/tests/http/interop_server.cpp`, built as `http_interop_server`, and `cpp/tests/http/bench.cpp`, built as `http_bench`.
- **Scratch data**: `.test-data/cpp-http/`.

## Requests for the lead

- **Close-on-exec race**: macOS has no `SOCK_CLOEXEC` and no `accept4`, so descriptors get `FD_CLOEXEC` through `fcntl` immediately after `socket()` / `accept()` / `pipe()`. A `fork`+`exec` on another thread inside that window could leak a socket. The `proc` library should start children with `posix_spawn` and `POSIX_SPAWN_CLOEXEC_DEFAULT`, which closes this for good.
- **`http` now depends on `base`** (only `json_helpers.cpp` needs it). Configure with `-DASTRALA_ONLY="base;http"`.
- **Default match order**: the original brief said "registration order = match order", but ARCHITECTURE.md section 16 asks for literal-before-parameter. The default is now `literal_first`, and `set_match_order(MatchOrder::registration)` gives Starlette's rule. Confirm which one the application should use.
- **413 body**: the body Python's `BodyLimitMiddleware` sends is `{"error":"Request body too large.","detail":"Request body too large."}`. The application should install an error renderer that writes this shape. The server's own default is `{"detail": ...}`.
- **No contract changes needed.**

## Changes since the first report (2026-12-09)

All changes add to the API. No signature, default or behaviour changed, except item 1 as requested (`%2F`/`%5C` used to be refused with 400; now such a path gets the router's normal not-found answer).

### 1. Encoded path separators: flagged, never routed

- **Parser**: new `normalize_path_flagged(raw) -> Result<NormalizedPath{path, encoded_separator}>` in `parser.hpp`. The server and `Request::synthetic` use it now. The old `normalize_path` still exists with the same signature and behaviour; it still refuses with 400.
- **Decoded path**: a segment whose decoded bytes contain `/` or `\` keeps them encoded as `%2F` / `%5C` (uppercase) inside that segment, so `path()` never gains a separator from an encoding. Because of this, `..%2F` is not a dot segment: `/static/..%2fapi/x` stays `/static/..%2Fapi/x`. `raw_path()` is the raw form as before. Routing and the static handler both see `path()`.
- **Request**: `bool path_has_encoded_separator() const`, plus a setter.
- **Router**: `handle()` uses an empty not-found match for a flagged request. Middleware still runs, so the application's guard can answer 401/403 first. Then the error renderer gives 404. There is no 405, no slash redirect and no route; `request.route()` is null.
- **StaticFiles::serve**: refuses a flagged request with 404 before touching the file system. It also refuses any relative path that contains `%2F` / `%5C`, even when it is called directly.
- **Still refused at parse time (400)**: NUL, control characters (`%00`, `%0a`, a raw TAB), invalid or overlong escapes (`%zz`, `%C0%AF`), invalid UTF-8, `..` above the root, absolute-form targets, a target that does not start with `/`, and a `#` in the target. More than 128 segments still gets 414.
- **Test `pentest_paths_never_reach_handlers_when_flagged`** (`tests/http/followup_test.cpp`): every path in `.test-data/pentest/p2_guard.py` plus 7 more is sent to a live server. The server has `/api/admin/users`, `/api/pub/{rest:path}`, a catch-all `/{all:path}`, and a static mount whose folder has `api/admin/users` and `users.txt` in it. For every flagged request, the test asserts that no handler ran, no file body was sent, the answer was 404, and the middleware saw the flag while `route()` stayed null. It also calls `StaticFiles::serve` directly with a flagged request.

  What the library does now (the "handler" column names the route that answered; "-" means none). Unflagged paths behave exactly as before:

| path sent | status | flagged | handler |
|---|---|---|---|
| `/api/admin/users` | 200 | no | admin |
| `//api/admin/users` | 200 | no | admin (normalised) |
| `/api/admin/users/` | 200 here | no | catch-all (no slash-redirect in this test router; 307 with `set_redirect_slashes`) |
| `/api//admin/users` | 200 | no | admin (normalised) |
| `/api/admin/./users` | 200 | no | admin (normalised) |
| `/static/../api/admin/users` | 200 | no | admin (normalised, the guard sees `/api/admin/users`) |
| `/a/../api/admin/users` | 200 | no | admin (normalised) |
| `/a/x/../../api/admin/users` | 200 | no | admin (normalised) |
| `/healthz/../api/admin/users` | 200 | no | admin (normalised) |
| `/api/pub/../admin/users` | 200 | no | admin (normalised) |
| `/API/ADMIN/USERS` | no match for admin | no | catch-all (routes are case-sensitive) |
| `/api/admin/users%2f` | 404 | yes | - |
| `/api/admin%2fusers` | 404 | yes | - |
| `/%61pi/admin/users` | 200 | no | admin (`%61` = `a`) |
| `/api/admin/users;x=1` | no match for admin | no | catch-all (`;` is part of the segment) |
| `/api/admin/users?x=/api/pub/` | 200 | no | admin (query) |
| `/api/admin/users#/a/x` | 400 | - | - (`#` is not allowed in a request target) |
| `/static/..%2fapi/admin/users` | 404 | yes | - (never reaches the static handler or the file system) |
| `/static/%2e%2e/api/admin/users` | 200 | no | admin (`%2e%2e` is `..`, normalised) |
| `/api/pub/..%2fadmin/users` | 404 | yes | - (does not match `/api/pub/{rest:path}`) |
| `/v1/../api/admin/users` | 200 | no | admin (normalised) |
| `/auth/login/../../api/admin/users` | 200 | no | admin (normalised) |
| `\api\admin\users` | 400 | - | - (target must start with `/`) |
| `/api/admin/users<TAB>` | 400 | - | - (raw control character in the request line) |
| `/api/admin/users%00` | 400 | - | - |
| `/api/admin/users%0a` | 400 | - | - |
| `http://127.0.0.1/api/admin/users` | 400 | - | - (absolute-form) |
| `/.//api/admin/users` | 200 | no | admin (normalised) |
| `/static/users.txt%2f` | 404 | yes | - |
| `/static/x%5c..%5cusers.txt` | 404 | yes | - |
| `/static/..%5cusers.txt` | 404 | yes | - |
| `/api/pub/a%2F..%2F..%2Fadmin` | 404 | yes | - |
| `/api/admin\users` (literal backslash) | 404 | yes | - |
| `/static%2fusers.txt` | 404 | yes | - |
| `/api/dataops/backups/..%2Fconfig.json` | 404 | yes | - (Starlette also gives 404) |

  "200" in this table means the test router's handler answered. In the app, the guard middleware runs first on the normalised path and gives 401/403 where the policy says so. Normalising is what makes the guard and the route agree on the path.
- **Updated test**: `server_smuggling` now expects 404 for `/a%2fb` and `/a%5cb` (it expected 400 before).

### 2. Streaming request bodies

- **`RouteOptions::streaming_body`** (new field at the end, default `false`): the route reads its body as a stream. On such a route `Request::body()` is refused with an error (500), so a multi-GiB upload can never be buffered by mistake. Use `Request::read_body(span)` (already there), or one of these new helpers in `multipart.hpp`:
  - `copy_body(Request&, FileSink&) -> Result<uint64_t>` reads in 256 KiB pieces.
  - `save_body_to_temp(Request&, dir) -> Result<SavedBody{TempFile file; uint64_t size}>` writes a new 0600 temp file. On any error the partial file is removed. Call `file.release()` (existing `TempFile` API) or rename the file to keep it.
  `read_form` also streams, as before.
- **Enforced while reading**, with the same code as buffered bodies:
  - The route's `body_limit` is the cap. A Content-Length over the cap gets 413 before anything is read. Chunked bodies get 413 as soon as the decoded total, or a single chunk size, passes the cap. A chunk size of more than 16 hex digits gets 400.
  - `Timeouts::read` applies to every read (408).
  - A body shorter than its Content-Length, or a client that closes mid-body, gets 400 ("Request body ended early" / "Connection lost").
  - After any body error the connection closes.
- **`RouteOptions::min_body_bytes_per_second`** (new, default 0 = off): a minimum average upload rate that applies after a 10 s grace (`kBodyRateGrace`). It stops a drip that stays just inside the read timeout from holding the connection forever; such a drip gets 408. `BodySource` gained a virtual `set_min_rate` with a default empty body.
- **Buffered handlers are unchanged.**
- **Tests** (`streaming_request_bodies`, `streaming_body_minimum_rate`):
  - a 48 MiB Content-Length body and a 3 MiB chunked body with uneven chunks go to disk, and the size on disk is checked;
  - `body()` is refused on a streaming route, and a buffered route still works;
  - 413 for an oversized Content-Length, for a chunked body crossing the 64 MiB cap, and for the chunk sizes `FFFFFFFFFFFFFFFF`, `7FFFFFFFFFFFFFFF` and `4000001`;
  - a body shorter than its Content-Length with the client half-closed gets 400;
  - a client that leaves mid-body: the handler gets 400 and no temp file is left;
  - a slow drip past the read timeout gets 408;
  - a one-byte-per-250-ms drip with a 1000 B/s minimum gets 408 after 9.5 to 13 s;
  - every error case checks that the upload folder is empty afterwards.

### 3. Streams-only server

- **`ServerOptions::streams_only`** (new, default `false`): `start()` binds no socket at all, and `host`, `port` and `listeners` are ignored. Only `serve_stream()` feeds the server; `port()` is 0. `stop()` works as before. `serve_stream()` now reaps finished connections before checking the connection cap.
- **For the app**: `Application::listen_streams_only()` (in `cpp/src/app/app.cpp`, which is not my file) can set `options.streams_only = true` instead of binding 127.0.0.1:0 with a refusing factory.
- **Test `streams_only_server_binds_nothing`**: the test counts listening sockets in the process before and after start (unchanged), with a bogus host to show it is ignored. It then serves three socketpair streams with tag and peer address, and stops the server.

### Builds and tests (2026-12-09, `-j3`)

- **Test count**: 65 test cases (60 before + 5 new), 0 failed checks in `build-http`, `build-http-asan` and `build-http-rel`. Each run takes about 35 s with ctest; the minimum-rate test alone takes about 10 s.
- **ThreadSanitizer**: the whole `test_http` suite ran in `build-http-tsan` with 65 tests and 0 reports.
- **Clean-up**: no ports are left listening in 18100–18149, and the scratch folders `.test-data/cpp-http/followup/uploads*` are empty after the runs.
