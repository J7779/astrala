// Update-feed signature check. Python reference: astrala/appupdate.py (NO_KEY, MAX_FEED, load_public_key,
// canonical, _no_dupes, _no_constants, verify) and tools/sign_update_feed.py (the signer).
#include "astrala/crypto/update_feed.hpp"

#include <set>

#include "astrala/crypto/codec.hpp"
#include "astrala/crypto/ed25519.hpp"

namespace astrala::crypto {
namespace {

constexpr std::string_view kNoKey =
    "Update checks are not set up for this build: it has no signing key, so update information could not be trusted.";
constexpr std::size_t kMaxScanDepth = 128;

// Walks JSON text that Json::parse already accepted and reports whether any object repeats a key (keys compared
// after unescaping, as Python's object_pairs_hook sees them).
class DuplicateScan {
public:
    explicit DuplicateScan(std::string_view text) noexcept : s_(text) {}
    // true when the text has no duplicated key (and the walk succeeded)
    bool clean() {
        const bool ok = value(0);
        ws();
        return ok && i_ == s_.size();
    }

private:
    void ws() noexcept {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
    }
    bool take(char c) noexcept {
        ws();
        if (i_ < s_.size() && s_[i_] == c) {
            ++i_;
            return true;
        }
        return false;
    }
    static void utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    bool hex4(std::uint32_t& v) noexcept {
        if (s_.size() - i_ < 4) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s_[i_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool string(std::string& out) {
        if (!take('"')) return false;
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (i_ >= s_.size()) return false;
            const char e = s_[i_++];
            switch (e) {
            case '"': case '\\': case '/': out.push_back(e); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                std::uint32_t cp = 0;
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && s_.substr(i_, 2) == "\\u") {
                    const std::size_t save = i_;
                    i_ += 2;
                    std::uint32_t lo = 0;
                    if (hex4(lo) && lo >= 0xDC00 && lo < 0xE000) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else {
                        i_ = save;
                    }
                }
                utf8(out, cp);
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool value(std::size_t depth) {
        if (depth > kMaxScanDepth) return false;
        ws();
        if (i_ >= s_.size()) return false;
        if (s_[i_] == '{') {
            ++i_;
            std::set<std::string> keys;
            if (take('}')) return true;
            do {
                std::string key;
                ws();
                if (!string(key) || !keys.insert(std::move(key)).second) return false;
                if (!take(':') || !value(depth + 1)) return false;
            } while (take(','));
            return take('}');
        }
        if (s_[i_] == '[') {
            ++i_;
            if (take(']')) return true;
            do {
                if (!value(depth + 1)) return false;
            } while (take(','));
            return take(']');
        }
        if (s_[i_] == '"') {
            std::string ignored;
            return string(ignored);
        }
        const std::size_t start = i_;
        while (i_ < s_.size() && s_[i_] != ',' && s_[i_] != ']' && s_[i_] != '}' && s_[i_] != ' ' && s_[i_] != '\t' &&
               s_[i_] != '\n' && s_[i_] != '\r')
            ++i_;
        return i_ > start;
    }

    std::string_view s_;
    std::size_t i_ = 0;
};

}   // namespace

Result<Bytes> update_feed_public_key(std::string_view text) {
    auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; };
    while (!text.empty() && is_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && is_space(text.back())) text.remove_suffix(1);
    auto raw = codec::base64_decode(text);
    if (!raw || raw->size() != kEd25519PublicKeySize) return fail("update_feed", std::string(kNoKey));
    return raw;
}

std::string update_feed_canonical(const Json& feed) {
    Json body = feed;
    (void)body.erase("signature");
    return body.canonical();
}

Result<Json> verify_update_feed(std::string_view raw, std::string_view public_key_base64) {
    auto fail_feed = [](std::string_view m) { return fail("update_feed", std::string(m)); };
    if (public_key_base64.empty()) return fail_feed(kNoKey);
    auto key = update_feed_public_key(public_key_base64);
    if (!key) return std::unexpected(key.error());
    if (raw.size() > kUpdateFeedMaxBytes) return fail_feed("The update information is larger than 256 KB; it was not read.");
    auto data = Json::parse(raw);
    if (!data) return fail_feed("The update information is not valid JSON.");
    if (!DuplicateScan(raw).clean()) return fail_feed("The update information has a duplicated field.");
    if (!data->is_object()) return fail_feed("The update information is not a JSON object.");
    Bytes sig;
    if (const Json* s = data->find("signature"); s != nullptr && s->is_string() && s->size() <= kUpdateFeedMaxSignatureChars) {
        if (auto d = codec::base64_decode(s->str())) sig = std::move(*d);
    }
    if (sig.size() != kEd25519SignatureSize) return fail_feed("The update information is not signed; it was ignored.");
    if (!ed25519_verify(*key, as_bytes(update_feed_canonical(*data)), sig))
        return fail_feed("The update information is not signed with Astrala's key; it was ignored.");
    return data;
}

}   // namespace astrala::crypto
