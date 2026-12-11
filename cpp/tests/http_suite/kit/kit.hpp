// Test kit (NP-08): one include for a ported Python HTTP test. See cpp/tests/kit/PORTING.md.
//
//   #include "kit/kit.hpp"
//   using namespace astrala::kit;
//   TEST(test_something) { ... }
//   KIT_MAIN
#pragma once

#include "kit/client.hpp"       // Client, ChatResult, sse_events, ndjson_lines        (tests/client.py)
#include "kit/env.hpp"          // repo_root, run_dir, tmp_path, free_port, run_command (tests/harness.py, conftest.py)
#include "kit/fake_http.hpp"    // FakeHttpServer base, py_str
#include "kit/fake_openai.hpp"  // fake::start, fake::BODIES ...                        (tests/fake_openai_server.py)
#include "kit/helpers.hpp"      // Api, ServerMode, start_fakes, FAKE, new_id           (tests/helpers.py)
#include "kit/http.hpp"         // Http, Response, RequestOptions, raw_request         (httpx)
#include "kit/json.hpp"         // J, obj, arr, ids, contains
#include "kit/runner.hpp"       // KIT_MAIN, skip, fixture, PARAM_TEST, ASSERT_MSG     (pytest)
#include "kit/server.hpp"       // Server, make_data, fake_provider_config, wait_for   (tests/harness.py)
#include "kit/websocket.hpp"    // WebSocket                                            (websockets)
#include "kit/mock_oidc.hpp"    // MockOIDC                                             (tests/mock_oidc.py)
#include "kit/fake_feeds.hpp"   // FakeFeed, FakeIndex, make_zip, make_wheel   (appupdate_fake_feed.py, engines_fake_index.py)
#include "kit/test_crypto.hpp"  // Ed25519Key, RsaKey, b64url, sha256_raw         (cryptography in tests)
#include "kit/ui.hpp"           // ui::browser, goto_, shot, wait_idle, ICON_CHECK   (tests/ui_common.py)
#include "kit/mcp.hpp"          // McpHttp, fake_mcp_stdio_spec                       (mcp SDK client, fake_mcp_stdio.py)
