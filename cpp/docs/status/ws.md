# ws — WebSocket (RFC 6455), server and client side

Namespace `astrala::ws`, static target `astrala_ws`. Depends only on the contract headers `astrala/base/result.hpp`
and `astrala/base/stream.hpp` (no link dependency on `astrala_base`). System libraries: CommonCrypto (`CC_SHA1`),
libc sockets / `poll` / `arc4random_buf`. Base64 is private to this library (RFC 4648, strict decoder).

## The Python app's WebSocket uses (the specification) and who ports each

`grep -rni websocket server.py astrala static/js tests tools` finds three places; the app has **no WebSocket
endpoint and no WebSocket client of its own**, and the browser UI (`static/js`) opens none.

| # | Where | What it does | Who ports it |
|---|-------|--------------|--------------|
| 1 | `server.py` (uvicorn, default `ws="auto"`; `websockets` 17.4 is installed) | No FastAPI WebSocket route exists. An upgrade request reaches Starlette's router, which finds no WebSocket route and closes before accepting: uvicorn answers HTTP 403 (behaviour of uvicorn + Starlette, from reading, not run here). | HTTP server worker: refuse `Upgrade: websocket` on every route (403), or route it to this library if a future endpoint needs it. |
| 2 | `astrala/lanserve.py` `LanGate.__call__` | The LAN listener closes every `websocket` scope with code 1008 before any route sees it; its uvicorn runs with `ws="none"`. Test: `tests/unit/test_lanserve.py::test_other_scope_types_never_reach_the_app` (websocket → `websocket.close` 1008, nothing reaches the app). | lanserve / HTTP server worker (a gate check before routing; this library is not involved). |
| 3 | `astrala/browser_tool.py` | Playwright drives headless Chromium (over Playwright's own pipe, not a WebSocket). Every WebSocket a *visited page* opens is closed: `ctx.route_web_socket("**/*", lambda ws: ws.close())`. | Browser tool port worker. If the C++ port drives Chrome through DevTools on `--remote-debugging-port`, it needs this library's client (`connect_tcp("127.0.0.1", "ws://127.0.0.1:<port>/devtools/browser/<id>")`, CDP messages can be several MB: raise `Options::limits` if needed); with `--remote-debugging-pipe` no WebSocket is needed. Blocking page WebSockets must be re-done with CDP (the Fetch domain does not see WebSockets). |

Who may connect / Origin / subprotocols / message sizes in the Python app: not applicable (no endpoint). This
library's defaults: cross-origin refused, no Origin allowed (non-browser clients), no subprotocol, 16 MiB frame and
message limits.

Python tests ported: none describe WebSocket behaviour of this library (the one test above belongs to the lanserve
port). The behaviour is specified by RFC 6455 and tested with the RFC's examples, an Autobahn-style case list and
interop against the `websockets` package.

## Public API

`astrala/ws/frame.hpp`
- `Limits { max_frame_payload, max_message }` (defaults `kDefaultMaxFramePayload` = `kDefaultMaxMessage` = 16 MiB);
  `kMaxControlPayload` 125, `kMaxCloseReason` 123, `kMaxFrameHeader` 14; close code constants `kCloseNormal`…
- `enum class Opcode`, `enum class Role { server, client }`, `MaskKey`.
- `close_code_sendable(code)` — 1000–1003, 1007–1014, 3000–4999.
- `close_code_for(const Error&)` — "protocol"→1002, "invalid_utf8"→1007, "limit"→1009, else 1011.
- `Utf8Validator { feed(span) ; complete() ; reset() }`, `valid_utf8(string_view)` — incremental, fails at the first bad byte.
- `Decoder(Role, Limits)`, `advance(span) -> Result<Step{consumed, optional<Event>}>`, `in_message()`. Streaming:
  only the 14-byte header is buffered; payload bytes are unmasked straight into the message. Sticky errors.
- `Event { Kind text|binary|ping|pong|close; data; close_code }`.
- `encode_frame(opcode, fin, payload, optional<MaskKey>)`, `close_payload(code, reason)`, `random_mask()`, `as_bytes(string_view)`.

`astrala/ws/handshake.hpp`
- `base64_encode`, `base64_decode` (strict, canonical only), `compute_accept(key)`; `kGuid`.
- Server: `ServerPolicy { allowed_origins, allow_same_origin = true, allow_missing_origin = true, origin_check hook,
  subprotocols }`; `accept_upgrade(method, headers, policy) -> Result<Accepted{accept, subprotocol, response_headers,
  response}>` (errors carry status 405 / 400 / 426 / 403); `refusal_response(const Error&)` (426 adds
  `Sec-WebSocket-Version: 13`).
- Client: `parse_url(ws:// | wss://) -> Url{secure, host, port, target, host_header}`;
  `build_client_request(url, extra_headers, subprotocols) -> ClientHandshake{request, key, offered_subprotocols}`;
  `parse_response_head(head)`; `verify_response(response, handshake) -> subprotocol`; `find_header`.

`astrala/ws/connection.hpp`
- `Options { limits, idle_timeout (0 = off), close_timeout = 5 s, write_timeout = 30 s, poll_interval = 200 ms }`.
- `Message { Kind text|binary|close; data; close_code }`.
- `Connection(ByteStream&, Role, Options, initial_bytes)` / `Connection(unique_ptr<ByteStream>, …)`; movable.
  - `receive(stop_token) -> Result<Message>` — blocking; answers pings, consumes pongs; close message = connection
    over (peer's code, 1005 for an empty close, 1006 when the stream ended or our close timed out). Errors:
    protocol / invalid_utf8 / limit (after sending 1002/1007/1009), timeout (keep-alive), cancelled (1001 sent),
    io, busy (second concurrent receiver), closed.
  - `send_text` (validates UTF-8), `send_binary`, `ping(payload ≤125)`, `close(code, reason)` — thread-safe under one
    writer lock; `close` waits for the peer's close up to `close_timeout` when no other thread is receiving.
  - `subprotocol()`, `set_subprotocol()`, `sent_close_code()`.
- `connect(ByteStream&, url, headers, subprotocols, options)` and an owning overload — the client handshake over any
  stream (a TLS stream supplied by the caller for wss://; TLS is not implemented here).
- `connect_tcp(ip_literal, url, headers, subprotocols, options)` — ws:// only, dials an already-checked IP literal
  (no name resolution: the SSRF policy is the caller's); wss:// is refused.

`astrala/ws/socket.hpp`
- `SocketStream(fd)` — `ByteStream` over a connected socket (non-blocking + `poll` timeouts, `SO_NOSIGPIPE`,
  `close()` = `shutdown(SHUT_RDWR)`, fd closed by the destructor).
- `connect_tcp(ip_literal, port, timeout)` — IPv4/IPv6 literals only.

Behaviour notes
- No extensions: RSV bits must be 0; `Sec-WebSocket-Extensions` is never offered and a response that selects one is
  refused. Lengths must use the shortest form; a 64-bit length with the top bit set is a protocol error. A length
  above `max_frame_payload` or a message total above `max_message` is refused from the header alone (1009); message
  buffers reserve at most 1 MiB ahead of the data actually received.
- Control frames: ≤125 bytes, final, allowed between fragments. Close: 1-byte payload → 1002; codes outside the
  sendable ranges (0–999, 1004–1006, 1015–2999, ≥5000) → 1002; reason not UTF-8 → 1007. A peer's close is echoed
  with its code (empty close echoed empty) and the stream is closed.
- Text is validated incrementally (fails on the first invalid byte, also across fragment boundaries).
- Thread model: any number of threads may send; one thread receives (a second gets "busy"); no queues — the
  receiver holds at most one partial frame header, one control payload (≤125 B) and one message (≤ max_message);
  the read buffer is 16 KiB (`kReadChunk`). Data received after our close frame is discarded.
- Keep-alive: after `idle_timeout` without incoming bytes a ping is sent; without any bytes for another
  `idle_timeout` receive fails "timeout". Timers and the stop token are checked every `poll_interval`.
- Origin: the default refuses an Origin whose host[:port] (default port by scheme) differs from Host, refuses
  `null`, non-http(s) origins, user info, and duplicate Origin headers; a missing Origin is allowed (configurable).
- Client handshake: response head ≤ 16 KiB (`kMaxResponseHead`), ≤ 64 headers; must be 101 with Upgrade/Connection,
  the exact accept value, no extension, and a subprotocol only from the offered list. Extra request headers may not
  contain CR/LF/NUL nor set Host/Upgrade/Connection/Sec-WebSocket-*.

## Tests (`cpp/tests/ws/`, 45 test cases)

- `frame_test.cpp` (20): RFC 6455 §5.7 samples (unmasked/masked "Hello", fragmented, ping, masked pong, 256 B and
  64 KiB binary headers, byte-exact encoder output); length boundaries 0/1/124/125/126/127/65535/65536/65537/200000
  in both roles; UTF-8 split across fragments at every cut; invalid UTF-8 at every position (fail-fast offset checked,
  also across fragments); UTF-8 vectors (overlongs, surrogates, >U+10FFFF, truncated); control frames between
  fragments; oversize / fragmented control frames; masking per role; every RSV bit; every undefined opcode;
  continuation/new-message sequencing errors; close codes valid/invalid (incl. 1005, 1006, 1015, <1000), 1-byte
  close, reason not UTF-8; truncation at every byte offset; 64-bit length with top bit, non-minimal lengths, huge
  length refused by the limit from the header alone; frame and message limits; sticky errors; **mutation loop: 5000
  iterations** (fixed-seed xorshift; flip/insert/delete/replace bytes of valid streams, random chunking, both roles).
- `handshake_test.cpp` (8): RFC 6455 accept example, RFC 4648 base64 vectors + invalid inputs, RFC §1.3 server
  example with subprotocol selection, Origin policy (same-origin, default ports, null, look-alike hosts, user info,
  duplicates, missing, hook), request validation (405/400/426 with refusal response), URL parsing, client request
  build → server accept → client verify round-trip and every verification failure, hostile response heads
  (truncation at every offset, limits, embedded NUL, 3000-iteration mutation loop).
- `connection_test.cpp` (15): echo over an in-memory bounded pipe and over a `socketpair` (0 B … 1 MiB, text),
  automatic pong, peer-initiated close echoed, empty close, **peer that never answers close** (returns after
  close_timeout), stream end without close (1006), 1002/1007/1009 sent on violations, keep-alive ping then timeout,
  keep-alive answered, stop token (1001 + "cancelled"), bytes read past the handshake decoded first, **concurrent
  send/receive** (2000 messages from one thread, pings from another, a reader thread, close while reading), second
  receiver refused.
- `interop_test.cpp` (2): `.venv` has `websockets` 17.4, run with `.venv/bin/python -I tests/ws/interop_peer.py`:
  our client ↔ its echo server on 127.0.0.1:18201 (0 B … 1 MiB binary, UTF-8 text, ping, subprotocol `chat`, close
  1000); its client ↔ our echo server on 127.0.0.1:18202 (same sizes, fragmented text and binary messages sent by
  `websockets`, ping/pong, Origin checked by the default same-origin policy, close 1000 "bye"). Skipped with a
  message if `.venv/bin/python` is missing.

Results: Debug-ish default (`build-ws`, RelWithDebInfo): 45/45; ASan+UBSan (`build-ws-asan`): 45/45; Release
(`build-ws-rel`): 45/45; zero warnings in all three. ThreadSanitizer (`build-ws-tsan`, configured with
`-DCMAKE_CXX_FLAGS=-fsanitize=thread -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread`): 45/45, no reports, 3 runs. The
default build was run 5 more times to look for timing flakiness: all passed. No ports left listening, no child left.

## Not implemented
- TLS (wss://) — by design: `connect()` takes a caller-supplied TLS `ByteStream`.
- Extensions (`permessage-deflate`) — by design, never offered or accepted.
- Outgoing fragmentation: `send_*` writes one frame per message (incoming fragmentation is fully supported).
- HTTP request parsing on the server side: `accept_upgrade` takes method + headers already parsed by the HTTP server;
  checking the HTTP version (≥1.1) of the request line is the HTTP server's job.

## Files
- `cpp/include/astrala/ws/{frame,handshake,connection,socket}.hpp`
- `cpp/src/ws/{frame,handshake,connection,socket}.cpp`, `cpp/src/ws/CMakeLists.txt`
- `cpp/tests/ws/{main,frame_test,handshake_test,connection_test,interop_test}.cpp`, `test_streams.hpp`, `interop_peer.py`

## Requests for the lead
- None required. Optional: a `tsan` option in `cpp/cmake/Hardening.cmake` (`ASTRALA_SANITIZE_THREAD`) so the thread
  sanitizer run is reproducible without passing `CMAKE_CXX_FLAGS` by hand.
- For the HTTP server worker: hand the upgraded connection as a `ByteStream` plus any bytes already read past the
  request head (`Connection`'s `initial` argument), and write `Accepted::response` (or `refusal_response(error)`).
