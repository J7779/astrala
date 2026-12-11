// JSON convenience over Client (port of the `r.json()` / `json=payload` uses in astrala/providers/openai_compat.py,
// astrala/hub.py, astrala/appupdate.py) and of openai_compat._error_text. Dicts are shown as compact JSON where
// Python would print their repr.
#include "astrala/netclient/jsonhttp.hpp"

namespace astrala::netclient {
namespace {

constexpr std::size_t kErrorTextBytes = 500;

std::string cut_utf8(std::string s, std::size_t max) {
    if (s.size() <= max) return s;
    std::size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;   // do not split a character
    s.resize(n);
    return s;
}

Result<JsonResponse> finish(Result<Response> r) {
    if (!r) return std::unexpected(r.error());
    JsonResponse out;
    out.head = static_cast<const ResponseHead&>(*r);
    out.raw = std::move(r->body);
    if (!out.raw.empty()) {
        if (auto j = Json::parse(out.raw)) {
            out.body = std::move(*j);
            out.parsed = true;
        } else if (out.head.status >= 200 && out.head.status < 300) {
            return fail("parse", "The server's answer is not valid JSON.", 502);
        }
    }
    return out;
}

}   // namespace

Result<JsonResponse> get_json(const Client& client, std::string url, std::vector<Header> headers, const Limits& limits,
                              std::stop_token stop) {
    Request req;
    req.url = std::move(url);
    req.headers = std::move(headers);
    req.headers.push_back({"Accept", "application/json"});
    return finish(client.fetch(req, limits, std::move(stop)));
}

Result<JsonResponse> post_json(const Client& client, std::string url, const Json& body, std::vector<Header> headers,
                               const Limits& limits, std::stop_token stop) {
    Request req;
    req.method = "POST";
    req.url = std::move(url);
    req.headers = std::move(headers);
    req.headers.push_back({"Content-Type", "application/json"});
    req.headers.push_back({"Accept", "application/json"});
    req.body = body.dump();
    return finish(client.fetch(req, limits, std::move(stop)));
}

std::string error_text(std::string_view body) {
    auto j = Json::parse(body);
    if (!j || !j->is_object()) return cut_utf8(std::string(body), kErrorTextBytes);
    const Json* err = j->find("error");
    const Json& e = err != nullptr ? *err : *j;
    if (e.is_object()) {
        const Json& m = e["message"];
        if (m.truthy()) return cut_utf8(m.is_string() ? m.str() : m.dump(), kErrorTextBytes);
        return cut_utf8(e.dump(), kErrorTextBytes);
    }
    return cut_utf8(e.is_string() ? e.str() : e.dump(), kErrorTextBytes);
}

}   // namespace astrala::netclient
