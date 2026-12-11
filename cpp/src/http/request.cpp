// Request accessors and body reading. Python reference: Starlette's Request (query_params last-wins on [], cookies
// last-wins, body() cached).
#include "astrala/http/request.hpp"

#include <algorithm>
#include <array>

namespace astrala::http {

namespace {

constexpr std::size_t kBodyReadChunk = 64 * 1024;

class StringBody final : public BodySource {
public:
    explicit StringBody(std::string data) : data_(std::move(data)) {}
    Result<std::size_t> read_body(std::span<char> into, std::uint64_t limit) override {
        if (data_.size() > limit) return fail("limit", "Request body too large.", 413);
        const auto n = std::min(into.size(), data_.size() - pos_);
        std::copy_n(data_.begin() + static_cast<std::ptrdiff_t>(pos_), n, into.begin());
        pos_ += n;
        return n;
    }
    bool finished() const noexcept override { return pos_ == data_.size(); }

private:
    std::string data_;
    std::size_t pos_ = 0;
};

}   // namespace

Request::Request(RequestHead head, std::string path, Params query, std::string remote_address,
                 std::uint16_t remote_port, std::uint64_t body_limit)
    : head_(std::move(head)),
      path_(std::move(path)),
      query_(std::move(query)),
      remote_address_(std::move(remote_address)),
      remote_port_(remote_port),
      body_limit_(body_limit) {
    for (const auto v : head_.headers.get_all("cookie")) {
        auto more = parse_cookie_header(v, kMaxCookies - std::min(kMaxCookies, cookies_.size()));
        for (auto& c : more) cookies_.push_back(std::move(c));
    }
}

Result<Request> Request::synthetic(std::string_view method, std::string_view target, Headers headers,
                                   std::string body) {
    RequestHead head;
    if (!is_token(method)) return fail("invalid", "Invalid method.", 400);
    if (target.empty() || target.front() != '/') return fail("invalid", "Target must start with '/'.", 400);
    head.method = std::string(method);
    head.target = std::string(target);
    const auto q = target.find('?');
    head.raw_path = std::string(target.substr(0, q));
    if (q != std::string_view::npos) head.raw_query = std::string(target.substr(q + 1));
    head.headers = std::move(headers);
    head.minor_version = 1;
    head.keep_alive = true;
    if (!body.empty()) {
        head.framing = BodyFraming::length;
        head.content_length = body.size();
    }
    auto path = normalize_path_flagged(head.raw_path);
    if (!path) return std::unexpected(path.error());
    auto query = parse_query(head.raw_query);
    if (!query) return std::unexpected(query.error());
    Request r(std::move(head), std::move(path->path), std::move(*query), "127.0.0.1", 0, kDefaultBodyLimit);
    r.encoded_separator_ = path->encoded_separator;
    r.owned_source_ = std::make_unique<StringBody>(std::move(body));
    r.source_ = r.owned_source_.get();
    return r;
}

std::optional<std::string_view> Request::query_param(std::string_view name) const noexcept {
    std::optional<std::string_view> out;
    for (const auto& [k, v] : query_) {
        if (k == name) out = v;
    }
    return out;
}

std::vector<std::string_view> Request::query_params(std::string_view name) const {
    std::vector<std::string_view> out;
    for (const auto& [k, v] : query_) {
        if (k == name) out.emplace_back(v);
    }
    return out;
}

std::optional<std::string_view> Request::cookie(std::string_view name) const noexcept {
    std::optional<std::string_view> out;
    for (const auto& [k, v] : cookies_) {
        if (k == name) out = v;
    }
    return out;
}

std::string_view Request::path_param(std::string_view name) const noexcept {
    for (const auto& [k, v] : path_params_) {
        if (k == name) return v;
    }
    return {};
}

void Request::set_route(const RouteInfo* route, Params params) noexcept {
    route_ = route;
    path_params_ = std::move(params);
}

std::optional<std::uint64_t> Request::content_length() const noexcept {
    if (head_.framing == BodyFraming::length) return head_.content_length;
    return std::nullopt;
}

bool Request::body_finished() const noexcept {
    if (head_.framing == BodyFraming::none) return true;
    return source_ != nullptr && source_->finished();
}

Result<std::size_t> Request::read_body(std::span<char> into) {
    if (head_.framing == BodyFraming::none || source_ == nullptr) return std::size_t{0};
    if (min_body_rate_ != 0) source_->set_min_rate(min_body_rate_, kBodyRateGrace);
    return source_->read_body(into, body_limit_);
}

Result<std::string_view> Request::body() {
    if (body_) return std::string_view(*body_);
    if (streaming_body_) return fail("invalid", "This route reads its body as a stream.", 500);
    std::string data;
    if (head_.framing == BodyFraming::length) {
        if (head_.content_length > body_limit_) return fail("limit", "Request body too large.", 413);
        data.reserve(static_cast<std::size_t>(head_.content_length));
    }
    std::string chunk(kBodyReadChunk, '\0');   // heap: connection threads have small stacks
    for (;;) {
        auto n = read_body(std::span<char>(chunk));
        if (!n) return std::unexpected(n.error());
        if (*n == 0) break;
        data.append(chunk.data(), *n);
    }
    body_ = std::move(data);
    return std::string_view(*body_);
}

}   // namespace astrala::http
