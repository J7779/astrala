# tls — status

`astrala_tls` (namespace `astrala::tls`): built-in HTTPS on Network.framework with an identity that exists in memory
only, and the plain-HTTP redirect-only port. It depends on `base`, `crypto`, Network.framework, Security.framework
and CoreFoundation. Its tests also link `http`.

## 1. Spike result: a keychain-free identity works

Both public, keychain-free routes give a `sec_identity_t` that `nw_listener` uses for TLS 1.2 and TLS 1.3 on
macOS 27.2 (SDK `MacOSX.sdk`, deployment target 27.0). The spike was `spike.cpp` in the session scratchpad: a
standalone program with an `nw_listener` on 127.0.0.1:18350–18353. Clients were Python 3.14 `ssl` (OpenSSL 3.5.9)
and `/usr/bin/curl`.

| Route | Result |
|---|---|
| A. `SecPKCS12Import(p12, {kSecImportExportPassphrase, kSecImportToMemoryOnly: kCFBooleanTrue})`. `kSecImportToMemoryOnly` is `API_AVAILABLE(macos(15.0))` and is in `SecImportExport.h`. The test `.p12` came from `openssl pkcs12 -export` (LibreSSL, legacy PBE). Then `sec_identity_create`. | Works. Import status 0, 1 item with an identity. TLS 1.3 (`TLS_AES_256_GCM_SHA384`) and TLS 1.2 (`ECDHE-RSA-AES256-GCM-SHA384`) handshakes completed, ALPN `http/1.1`. |
| B. `SecCertificateCreateWithData` + `SecKeyCreateWithData` (PKCS#1 RSA, or X9.63 `04‖X‖Y‖d` EC) + **`SecIdentityCreate`**. That function is public in this SDK: `SecIdentity.h`, `API_AVAILABLE(macos(10.12))`, returns NULL when the key does not match the certificate. Then `sec_identity_create`. | Works for RSA-2048 and P-256. TLS 1.3 and TLS 1.2 handshakes completed (`ECDHE-RSA-…`, `ECDHE-ECDSA-AES256-GCM-SHA384`). |

Checked after every experiment and after every test run: `security list-keychains` printed the same two entries
(the read-only command the brief allows), and `find ~/Library/Keychains` listed the same files. Both stayed
unchanged throughout.

**Chosen: route B.** It does everything A does with far less hand-written code. A would need a hand-written PKCS#12
encoder: PBES2 shrouded key bag, cert bags, `localKeyId`, MAC, and a random password. That is about 300 lines of new
parser-facing code, and its only purpose would be to be parsed again by Security.framework.

- B never builds a password-protected blob.
- B gets the key/certificate check from `SecIdentityCreate` as well.
- B leaves `SecPKCS12Import` out of the binary entirely. That function imports into a keychain when the memory-only
  flag is missing, so the symbol test now forbids it.

The hand-written PFX encoder from the architecture document (§4.7.2) was therefore **not written**. If the lead
still wants route A, it is proven to work. Only the encoder is missing.

Not needed: Secure Transport (deprecated, no TLS 1.3). The §4.7.4 fallback is not needed either, and
`tls::available()` returns true.

## 2. Public API

`#include "astrala/tls/tls.hpp"`, `"astrala/tls/redirect.hpp"`, `"astrala/tls/pem.hpp"`.

- **`tls::available(std::string* why = nullptr)`**: true in this build.
- **`Identity::from_pem(cert_pem, key_pem)`** and **`Identity::from_files(cert, key)`** each give a
  `shared_ptr<const Identity>`.
  - Accepted certificate input: the `CERTIFICATE` blocks in file order, leaf first. Text between blocks and other
    labels are ignored, so a combined file works.
  - Accepted key input: exactly one of `PRIVATE KEY` (PKCS#8), `RSA PRIVATE KEY` (PKCS#1) or `EC PRIVATE KEY` (SEC1).
    `EC PARAMETERS` blocks are ignored.
  - Supported keys: RSA 2048–8192 bits, and EC P-256/P-384/P-521.
  - Refused, each with a message:
    - encrypted keys (`ENCRYPTED PRIVATE KEY`, `Proc-Type`/`DEK-Info` headers): the message gives the `openssl pkey`
      command that decrypts them;
    - Ed25519/Ed448 keys;
    - several keys in one file;
    - a key that does not match the leaf: different type, different public key, or a failed signature round trip
      (a random probe signed with the key and verified with the certificate);
    - a chain out of order: certificate i+1 must have issued certificate i (normalised issuer/subject compare);
    - more than 16 certificates;
    - files over 1 MiB.
  - `from_files` names both files in its errors. Checking file modes is left to the caller.
  - Accessors: `key_type()`, `key_bits()`, `chain_length()`.
- **`Listener::start(identity, ListenerOptions{host, port, max_connections=1024, handshake_timeout=10 s}, AcceptHandler)`**
  gives a `unique_ptr<Listener>`.
  - Methods: `port()`, `open_connections()`, `stop()` (idempotent; the destructor calls it).
  - `AcceptHandler = function<void(unique_ptr<ByteStream>, Peer{address, port})>`. It runs on the listener's
    dispatcher `std::jthread`, never on a dispatch queue.
  - TLS settings:
    - min TLS 1.2, max TLS 1.3;
    - cipher suites appended explicitly: the TLS 1.3 AES-128-GCM, AES-256-GCM and ChaCha20 suites, plus
      ECDHE-ECDSA/RSA with AES-128/256-GCM and ChaCha20-Poly1305 for TLS 1.2;
    - `peer_authentication_required = false`;
    - ALPN `http/1.1` only.
  - The stream (`TlsStream`):
    - `read` issues one `nw_connection_receive(1, 64 KiB)` at a time and waits with the read timeout.
    - `write` sends at most 256 KiB at a time and waits for each completion with the write timeout. A write timeout
      cancels the connection.
    - `close` cancels gracefully, waking blocked readers and writers. It is idempotent.
    - `set_timeouts` behaves as `stream.hpp` specifies.
    - A TLS end without close_notify (`errSSLClosedNoNotify`) counts as EOF.
- **`RedirectListener::start(RedirectOptions{host, port, public_url, https_port})`**: `port()`, `stop()`. The free
  functions `https_base`, `location_for` and `redirect_response(head, public_url, https_port)` are public for tests.
- **`pem::parse_certificates`** and **`pem::parse_private_key`** (pure C++).

### Usage in the server's `main()`

```cpp
#include "astrala/http/http.hpp"
#include "astrala/tls/redirect.hpp"
#include "astrala/tls/tls.hpp"

http::ServerOptions so;   // the plain listener stays (loopback / LAN as configured)
auto server = std::make_unique<http::Server>(router, so);
if (auto st = server->start(); !st) return die(st.error());

std::unique_ptr<tls::Listener> https;
std::unique_ptr<tls::RedirectListener> redirect;
if (!cfg.tls_cert.empty()) {
    auto id = tls::Identity::from_files(cfg.tls_cert, cfg.tls_key);
    if (!id) return die("TLS certificate or key could not be loaded: " + id.error().message);   // exit 1
    auto l = tls::Listener::start(*id, {.host = cfg.host, .port = cfg.port, .max_connections = so.max_connections},
        [srv = server.get()](std::unique_ptr<ByteStream> s, tls::Peer p) {
            (void)srv->serve_stream(std::move(s), p.address, p.port, "main", /*is_tls=*/true);   // 503 above the cap
        });
    if (!l) return die(l.error().message);
    https = std::move(*l);
    if (cfg.http_redirect_port != 0) {
        auto r = tls::RedirectListener::start({.host = cfg.host, .port = cfg.http_redirect_port,
                                               .public_url = cfg.public_url, .https_port = https->port()});
        if (!r) return die(r.error().message);
        redirect = std::move(*r);
    }
}
// shutdown, in this order:
if (redirect) redirect->stop();
if (https) https->stop();     // stops accepting, closes live TLS streams (their reads/writes fail "io")
server->stop();
```

## 3. Matching the Python reference

- `astrala/tlsredirect.py` is ported in `redirect.cpp`:
  - 308 only; the headers are exactly `Content-Length: 0`, `Connection: close`, `Cache-Control: no-store`,
    `X-Content-Type-Options: nosniff`, `Location`;
  - no cookie is read or set;
  - `https_base` follows `_HOST_RE` and `_V6_RE`, uses the https `public_url` netloc as urllib's `urlsplit` gives
    it, and leaves the port out for 443;
  - `location_for` follows `_PATH_RE`, the `//` check, the backslash check and the 2048-byte limit;
  - limits: 8192-byte head (the asyncio `readuntil` limit), 5 s read, more than 200 concurrent connections → 503 as
    Python answers (the architecture text said "closed");
  - a malformed, oversized, slow or incomplete head → 400;
  - Python's `str.strip()` whitespace set (including `\x85` and `\xa0`) is used for the Host value.
- Deliberate deviations, all stricter:
  1. **Possible bug in Python:** `_HOST_RE`/`_PATH_RE` use `$`, which also matches before a trailing `\n`. A request
     line `GET /a\n HTTP/1.1` or a `Host: a\n:80` therefore passes the check, and a bare LF reaches the `Location`
     header. The C++ port matches the whole string, so these cases give `/` or 400. Both cases are tested.
  2. If urllib would raise on the `public_url` (unbalanced brackets), the C++ port ignores it and falls back to the
     Host header. Python would raise inside the handler, and the client would get no answer.
  3. After answering, the C++ port half-closes and reads up to 64 KiB of any unread request body (for at most
     500 ms) before closing. Without this, a POST body could make the kernel reset the connection before the client
     reads the 308.
- `tests/integration/test_tls.py` behaviour is reproduced against the C++ listener:
  - the TLS 1.3 handshake;
  - TLS 1.2 gives an `ECDHE-` suite with GCM or ChaCha20;
  - TLS 1.0 and 1.1 with `ALL:@SECLEVEL=0` are refused with the server's `protocol version` alert;
  - TLS 1.2 limited to `AES128-SHA:AES256-SHA:AES128-GCM-SHA256:ECDHE-RSA-AES128-SHA` is refused (the same identity
    in the spike, without the explicit suite list, accepted `AES128-SHA`, so the suite list is what refuses it);
  - plain HTTP to the TLS port gets no HTTP bytes.

## 4. Tests

There are 32 tests in `test_tls`. Every run passed in all four builds, with 0 warnings (`-Werror`).

| Build | Folder | Result |
|---|---|---|
| default (RelWithDebInfo) | `cpp/build-tls` | 32 tests, 0 failed checks, about 20 s |
| ASan + UBSan | `cpp/build-tls-asan` | 32 tests, 0 failed checks |
| Release | `cpp/build-tls-rel` | 32 tests, 0 failed checks |
| ThreadSanitizer (once) | `cpp/build-tls-tsan`, `-DASTRALA_SANITIZE_THREAD=ON` | 32 tests, 0 failed checks, **0 ThreadSanitizer reports** |

- **Leaks:** LeakSanitizer is not available on this platform, so `/usr/bin/leaks --atExit -- test_tls` was run on
  the default build instead: "0 leaks for 0 total leaked bytes". Under `leaks`, three curl comparisons fail only
  because `MallocStackLogging` notices end up in curl's captured stderr.
- **Keychain:** `security list-keychains` and the `~/Library/Keychains` file list were unchanged after every run.

### What the tests cover

- **Certificates:** `/usr/bin/openssl` makes them in `.test-data/cpp-tls/<build folder>/`:
  - an EC root CA and an EC intermediate CA;
  - an RSA-2048 leaf (PKCS#8 and PKCS#1 keys) issued by the root;
  - a P-256 leaf (PKCS#8 and SEC1 keys) issued by the intermediate;
  - encrypted keys (PKCS#8 PBES2 and traditional `Proc-Type`) and an unrelated key.
- **Redirect (10 tests, the port of `tests/unit/test_tlsredirect.py`):**
  - all 7 Python cases;
  - the exact response bytes;
  - a POST with an unread 40 KB body still gets its 308;
  - the head size limit exactly at 8192 and at 8193;
  - the 5 s slow-client 400, timed;
  - malformed request lines;
  - `public_url` parsing cases;
  - the LF cases;
  - 200 idle connections followed by a 503, then a 308 again;
  - a prompt `stop()` with a slow client attached;
  - a port reused after stop;
  - a host name refused.
- **PEM and identity (7 tests):**
  - RSA PKCS#8 and PKCS#1;
  - EC PKCS#8 and SEC1 with a chain;
  - a combined cert+key file, an `EC PARAMETERS` block, CRLF line ends;
  - an EC key without a public point (taken from the certificate, and refused against the wrong certificate);
  - a key that does not match, a key of the wrong type, a reversed chain, an unrelated second certificate;
  - both encrypted forms, a missing key, a missing certificate, two keys, Ed25519;
  - `from_files` with a missing file, more than 16 certificates, more than 1 MiB, a header inside a body, a missing
    END line;
  - every prefix of a chain and a key (through `Identity::from_pem`, Security.framework included);
  - a **mutation loop of 4,000 iterations** with a fixed seed (xorshift64*) over six samples: every iteration goes
    through both parsers, and every 8th also through `Identity::from_pem`.
- **Listener (10 tests):**
  - versions and suites for the RSA and the EC-chain identity, as listed in §3;
  - TLS 1.2 ChaCha20 and AES128-GCM chosen explicitly;
  - ALPN `http/1.1` chosen when the client offers `h2,http/1.1`;
  - a Python client trusting only the root verifies the name and the chain and receives 2 certificates (the
    intermediate is sent, the leaf once);
  - `/usr/bin/curl` with `--cacert` verifies the chain. It uses Secure Transport here, so TLS 1.2 at most. A 1 MiB
    download completes. `--tlsv1.0 --tls-max 1.1` is refused;
  - plain HTTP gets nothing;
  - a silent client is closed after the 1 s handshake timeout (test setting);
  - a truncated ClientHello is closed;
  - 120 concurrent HTTPS requests all return `ok`;
  - `max_connections = 2`: the third connection is cancelled at once;
  - stream semantics: a read timeout gives `"timeout"`, then a ping/pong exchange, then EOF, an idempotent close, and
    a write after close fails;
  - `stop()` wakes a blocked reader in under 2 s;
  - start errors (host name, no identity, no handler, port in use → `"io"`), a restart on the same port, `::1`.
- **HTTP through `Server::serve_stream` (4 tests):**
  - GET with keep-alive (5 requests on one connection), a 1 MiB response, a 404;
  - a 1 MiB POST (content checked byte by byte, `is_tls()` true);
  - a 300 KB chunked upload with curl;
  - SSE read for 50 events, then the client disconnects mid-stream: the producer notices and the connection count
    returns to 0;
  - stopping the listener and the server with a live SSE stream takes under 3 s.
- **Keychain symbols (1 test):** `/usr/bin/nm -u -j` on `libastrala_tls.a` and on the test binary itself. It fails
  on any `_SecKeychain*`, `_SecItemAdd/CopyMatching/Update/Delete/Import/Export`,
  `_SecIdentityCreateWithCertificate`, `_kSecImportExportKeychain`, `_kSecUseDataProtectionKeychain`,
  `_kSecUseKeychain` or `_SecPKCS12Import`. It also requires `_SecIdentityCreate` and `_SecKeyCreateWithData` to be
  listed, which shows `nm` really read the imports.

## 5. Limits and constants

| Constant | Value |
|---|---|
| `kDefaultHandshakeTimeout` | 10 s |
| `kDefaultMaxConnections` | 1024 (handshaking + handed-out) |
| `kReceiveChunkBytes` | 64 KiB inbound buffered per stream |
| `kSendChunkBytes` | 256 KiB in flight per stream |
| `kStartTimeout` | 5 s |
| `kStopTimeout` | 10 s per wait |
| `pem::kMaxPemFileBytes` | 1 MiB |
| `kMaxChainCertificates` | 16 |
| `kMaxPemBlocks` | 64 |
| RSA key size | 2048–8192 bits |
| `kRedirectMaxHeadBytes` | 8192 |
| `kRedirectReadTimeout` | 5 s |
| `kRedirectMaxConnections` | 200 |
| Redirect write timeout | 5 s |
| Redirect drain | 500 ms / 64 KiB |

## 6. Not implemented, and caveats

- **The PKCS#12 encoder (route A)** is not written; route B is used instead (§1).
- **Key wiping:**
  - Our buffers are wiped: decoded DER, collected base64 text, the key data, and the key file text in `from_files`.
  - `SecKeyCreateWithData` keeps its own copy inside Security.framework, which we cannot wipe.
  - The caller's PEM string passed to `from_pem` belongs to the caller.
- **Session tickets and resumption** use the framework defaults. There is no OCSP stapling and no SNI-based
  certificate choice (there is one identity).
- **Client tools:**
  - `/usr/bin/curl` on this Mac is built on Secure Transport, so it cannot do TLS 1.3. TLS 1.3 is tested with Python.
  - The tests need `.venv/bin/python` (3.14 here) for `get_unverified_chain`.
- **Changed files need a restart** (as in Python): the identity is built once.
- **Wiring is not done:** the application wiring (config, `main()`, `ASTRALA_TLS_CERT`/`ASTRALA_TLS_KEY`,
  `http_redirect_port`) belongs to the core package. The snippet above shows how.

## 7. Requests for the lead

1. **Architecture document:**
   - §4.7 should name `cpp/src/tls/` and `astrala_tls`, and §4.7.2 should describe route B, with
     `SecIdentityCreate` as a public in-memory API, instead of the PKCS#12 encoder.
   - §4.7.3 says "above 200 the connection is closed" for the redirect port; the Python reference (and this port)
     answers 503.
2. **CPP_COMMON** says Objective-C++ shims live in `cpp/src/platform/`. None were needed: Network.framework and
   Security.framework have C interfaces, and blocks work in C++ (Apple clang enables `-fblocks`). The library is
   plain `.cpp`.
3. **Python `astrala/tlsredirect.py`** (for the Python workers): the `$`-before-newline issue in §3 deviation 1.
   Use `re.fullmatch` or `\Z`.
4. **For the core package's `main()`:**
   - Pass the server's `max_connections` to `ListenerOptions::max_connections` as well. `serve_stream` enforces the
     cap again with 503.
   - Stop the TLS listener before `http::Server::stop()`.
   - Never call `Listener::stop()` from inside the AcceptHandler.

## Files

- `cpp/include/astrala/tls/tls.hpp`, `redirect.hpp`, `pem.hpp`
- `cpp/src/tls/CMakeLists.txt`, `pem.cpp`, `identity.cpp`, `identity_impl.hpp`, `cf.hpp`, `listener.cpp`,
  `redirect.cpp`
- `cpp/tests/tls/main.cpp`, `support.hpp`, `support.cpp`, `fixture.hpp`, `redirect_test.cpp`, `pem_test.cpp`,
  `listener_test.cpp`, `http_test.cpp`, `keychain_test.cpp`
- `cpp/docs/status/tls.md`
