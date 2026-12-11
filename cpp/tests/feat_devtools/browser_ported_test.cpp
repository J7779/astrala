// Port of tests/unit/test_mcpx_browser.py::test_only_http_schemes (builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3)):
// the four addresses of the Python test, each refused by the browser tool's URL check.
#include "astrala/feat_devtools/browser.hpp"
#include "test.hpp"

namespace br = astrala::feat_devtools::browser;
using astrala::Json;

TEST(browser_ported_only_http_schemes) {
    for (const char* bad : {"file:///etc/passwd", "chrome://settings", "javascript:alert(1)", "ftp://example.com/"}) {
        auto r = br::check_url(Json(bad));
        CHECK(!r.has_value());
        if (r) std::fprintf(stderr, "  accepted %s as %s\n", bad, r->c_str());
    }
}
