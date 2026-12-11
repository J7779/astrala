// Secret redaction for log lines, exports and backups: port of astrala/redact.py (redact, redact_obj,
// SECRET_KEY_RE, URL_PATTERNS). Every pattern of _PATTERNS runs on astrala::textlib (Pike VM, linear in the text);
// the PEM back-reference and the multi-character look-aheads of the Python patterns are rewritten as equivalent
// linear constructions (see redact.cpp). Nothing here throws: on any internal failure the whole text is replaced by
// the mask (fail closed: never shows more than Python would).
//
// The Redactor is provided to the core through Services::provide<astrala::feat_dataops::Redactor>() in the dataops
// install hook, so the log (and any package) can find<Redactor>() it.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "astrala/base/json.hpp"

namespace astrala::feat_dataops {

// Python redact.MASK.
inline constexpr std::string_view kMask = "[REDACTED]";
// redact_obj depth after which a whole value is masked (Python _depth > 64).
inline constexpr int kRedactObjMaxDepth = 64;

// Python redact(text): every recognised secret replaced by [REDACTED]. Empty text stays empty. Never throws.
[[nodiscard]] std::string redact(std::string_view text) noexcept;
// dataops._redact_urls: only credentials inside URLs (user:password@, :password@, secret-named query parameters).
[[nodiscard]] std::string redact_urls(std::string_view text) noexcept;
// Why the patterns could not be compiled (then every redact() returns the mask), or nullopt when all is well.
[[nodiscard]] std::optional<std::string> redact_problem();
// SECRET_KEY_RE.match(key): a key name whose value is a secret (api_key, client_secret, password, cookie, ...).
[[nodiscard]] bool is_secret_key(std::string_view key) noexcept;
// Python redact_obj(obj): a copy with strings redacted and non-empty strings / objects under secret keys masked.
[[nodiscard]] Json redact_obj(const Json& value) noexcept;

// The service other packages find through Services::find<Redactor>().
class Redactor {
public:
    virtual ~Redactor() = default;
    // redact(text), see above.
    [[nodiscard]] virtual std::string redact(std::string_view text) const noexcept { return feat_dataops::redact(text); }
    // redact_obj(value), see above.
    [[nodiscard]] virtual Json redact_obj(const Json& value) const noexcept { return feat_dataops::redact_obj(value); }
};

}   // namespace astrala::feat_dataops
