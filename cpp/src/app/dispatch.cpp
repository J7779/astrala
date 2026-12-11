// Item 32 (2026-12-09): Services::dispatch, an in-process route call as a principal (Python selftools.call_route),
// and Services::feature_loaded. The call goes through Router::handle, so the pipeline (pipeline.cpp) applies to it
// the same code as to an HTTP request; only the network-origin steps are skipped there, keyed on InternalCall.
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include "fileio.hpp"   // cpp/src/http: pread on every platform

#include "astrala/base/encoding.hpp"
#include "astrala/base/text.hpp"
#include "internal.hpp"

namespace astrala::app {

namespace {

// Nesting depth of the dispatch whose handler runs on this thread (0 = none). Set by each worker for its own call.
thread_local int t_dispatch_depth = 0;

bool plain_path(std::string_view path) noexcept {
    if (path.empty() || path.front() != '/' || path.size() > 2048) return false;
    return std::ranges::all_of(path, [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u > 0x20 && u < 0x7f && c != '?' && c != '#';
    });
}

// "a=1&b=x" from an object of scalars (null values left out, as Python's call_route); nullopt if not such an object.
std::optional<std::string> query_string(const Json& query) {
    if (query.is_null()) return std::string();
    if (!query.is_object()) return std::nullopt;
    std::string out;
    for (const auto& [k, v] : query.members()) {
        std::string value;
        if (v.is_null()) continue;
        if (v.is_string()) {
            value = v.str();
        } else if (v.is_bool()) {
            value = v.bool_or(false) ? "True" : "False";   // Python str(bool), as urlencode writes it
        } else if (v.is_number()) {
            value = v.dump();
        } else {
            return std::nullopt;
        }
        if (!out.empty()) out += '&';
        out += encoding::percent_encode_plus(k);
        out += '=';
        out += encoding::percent_encode_plus(value);
    }
    return out;
}

Result<std::string> file_bytes(http::Response& resp, std::uint64_t cap) {
    http::FileBody* f = resp.file_body();
    if (f == nullptr) return std::string();
    if (f->length > cap) return fail("reply_too_large", "The reply is too large for an in-process call.", 413);
    std::string out(static_cast<std::size_t>(f->length), '\0');
    std::size_t got = 0;
    while (got < out.size()) {
        const auto n = fileio::pread_at(f->fd.get(), out.data() + got, out.size() - got, f->offset + got);
        if (n <= 0) return fail("io", "The reply could not be read.", 500);
        got += static_cast<std::size_t>(n);
    }
    return out;
}

}   // namespace

std::shared_ptr<const InternalCall> internal_call_of(http::Request& request) noexcept {
    const auto* call = std::any_cast<std::shared_ptr<const InternalCall>>(&request.context());
    return call != nullptr ? *call : nullptr;
}

// One dispatch running on its worker thread. The request lives here, so the handler's references stay valid even
// when the caller stopped waiting (time limit).
struct ServicesImpl::DispatchJob {
    explicit DispatchJob(http::Request r) : request(std::move(r)) {}
    http::Request request;
    std::mutex mutex;                     // guards done and response
    std::condition_variable cv;
    bool done = false;
    std::optional<http::Response> response;
};

void ServicesImpl::set_router(std::shared_ptr<const http::Router> router) {
    std::lock_guard lock(dispatch_mutex_);
    router_ = std::move(router);
}

void ServicesImpl::mark_feature_loaded(std::string name) {
    std::lock_guard lock(dispatch_mutex_);
    if (std::ranges::find(loaded_, name) == loaded_.end()) loaded_.push_back(std::move(name));
}

bool ServicesImpl::feature_loaded(std::string_view name) const {
    std::lock_guard lock(dispatch_mutex_);
    return std::ranges::find(loaded_, name) != loaded_.end();
}

void ServicesImpl::set_stream_route(std::string pattern) {
    std::lock_guard lock(dispatch_mutex_);
    stream_routes_.push_back(std::move(pattern));
}

bool ServicesImpl::stream_route(std::string_view pattern) const {
    std::lock_guard lock(dispatch_mutex_);
    return std::ranges::find(stream_routes_, pattern) != stream_routes_.end();
}

void ServicesImpl::stop_dispatch() noexcept {
    std::vector<std::pair<std::shared_ptr<DispatchJob>, std::jthread>> workers;
    {
        std::lock_guard lock(dispatch_mutex_);
        dispatch_stopped_ = true;
        workers.swap(workers_);
    }
    workers.clear();   // joins each worker (its handler finishes; nothing interrupts a handler)
}

void ServicesImpl::set_critical_failure(std::string feature) {
    std::lock_guard lock(dispatch_mutex_);
    if (critical_failure_.empty()) critical_failure_ = std::move(feature);
    degraded_.store(true, std::memory_order_release);
}

std::string ServicesImpl::critical_failure() const {
    std::lock_guard lock(dispatch_mutex_);
    return critical_failure_;
}

std::optional<std::int64_t> ServicesImpl::note_refusal() noexcept {
    refused_.fetch_add(1);
    const std::int64_t now =
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    std::int64_t last = refusal_logged_at_.load();
    if ((last < 0 || now - last >= 10) && refusal_logged_at_.compare_exchange_strong(last, now)) return refused_.exchange(0);
    return std::nullopt;
}

std::string ServicesImpl::critical_message() const {
    return std::format("Astrala could not start a required part: {}. See the log.", critical_failure());
}

Result<DispatchReply> ServicesImpl::dispatch_impl(const Principal& as, std::string_view method, std::string_view path,
                                                  const Json& query, const Json& body, const DispatchOptions& options) {
    // 0. item 33: a critical feature failed: nothing runs in-process either
    if (degraded()) return fail("unavailable", critical_message(), 503);
    // 1. who and what (cheap refusals first)
    if (as.id.empty()) return fail("unauthorized", "An in-process call needs a signed-in principal.", 401);
    static constexpr std::array<std::string_view, 6> kMethods{"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE"};
    if (std::ranges::find(kMethods, method) == kMethods.end())
        return fail("invalid", "That method cannot be called in-process.", 405);
    if (as.via == Via::web_key)
        return fail("forbidden", "A published agent's web key cannot make in-process calls.", 403);
    if (t_dispatch_depth >= kDispatchMaxDepth) return fail("loop", "In-process calls nest too deeply.", 508);
    if (!plain_path(path)) return fail("invalid", "Not a valid path for an in-process call.", 400);
    const auto qs = query_string(query);
    if (!qs) return fail("invalid", "The query must be an object of plain values.", 400);

    std::shared_ptr<const http::Router> router;
    {
        std::lock_guard lock(dispatch_mutex_);
        if (dispatch_stopped_) return fail("unavailable", "The server is stopping.", 503);
        router = router_;
        // Reap finished workers (their handler has returned; join is immediate).
        std::erase_if(workers_, [](auto& w) {
            std::lock_guard job_lock(w.first->mutex);
            return w.first->done;
        });
    }
    if (!router) return fail("unavailable", "In-process calls are not available yet.", 503);

    // 2. the account as it stands now (disabled, deleted, demoted, key revoked: as the session path re-reads it)
    auto fresh = auth().refresh(as);
    if (!fresh) return std::unexpected(fresh.error());
    if (!*fresh) return fail("forbidden", "This account is no longer active.", 403);
    if ((*fresh)->via != as.via) return fail("forbidden", "This account is no longer active.", 403);

    // 3. the request, parsed and normalised by the same code as one from a socket
    const bool has_body = method != "GET" && method != "HEAD";
    std::string payload = has_body ? (body.is_null() ? std::string("{}") : body.dump()) : std::string();
    http::Headers headers;
    headers.add("Host", "127.0.0.1");
    headers.add("Accept", "application/json");
    if (has_body) headers.add("Content-Type", "application/json");
    std::string target(path);
    if (!qs->empty()) target += "?" + *qs;
    auto request = http::Request::synthetic(method, target, std::move(headers), std::move(payload));
    if (!request) return fail("invalid", "Not a valid path for an in-process call.", 400);

    // 4. routes that cannot answer in-process: decided on the very path the router will match
    if (const auto m = router->match(method, request->path()); m.kind == http::Router::Match::Kind::found && m.route) {
        if (m.route->streaming_body) return fail("unsupported", "Uploads cannot be called in-process.", 400);
        if (stream_route(m.route->pattern)) return fail("unsupported", "Streaming routes cannot be called in-process.", 400);
        // Item 34: an API key let past the app-surface rule never writes through a sign-in package in-process.
        // Sessions are refused there by the handlers' CSRF re-check (item 32); a key is exempt from CSRF, so the
        // core refuses it here, on the route's owner, whatever the handler does (Python: call_route is only used
        // by the management tools, none of which is a sign-in write).
        if (options.key_may_use_app_routes && (*fresh)->via == Via::api_key && has_body &&
            (m.route->tag == "auth" || m.route->tag == "authx"))
            return fail("forbidden", "This action needs a signed-in browser session, not an API key.", 403);
    }
    const int depth = t_dispatch_depth + 1;
    // Item 34: the opt-in counts only for an API key (the fresh principal's kind, which equals the caller's).
    const bool key_app_routes = options.key_may_use_app_routes && (*fresh)->via == Via::api_key;
    request->context() = std::make_shared<const InternalCall>(InternalCall{std::move(**fresh), depth, key_app_routes});

    // 5. run it on a worker, wait at most the time limit
    auto job = std::make_shared<DispatchJob>(std::move(*request));
    {
        std::lock_guard lock(dispatch_mutex_);
        if (dispatch_stopped_) return fail("unavailable", "The server is stopping.", 503);
        workers_.emplace_back(job, std::jthread([job, router, depth] {
            t_dispatch_depth = depth;
            http::Response resp = router->handle(job->request);
            std::lock_guard job_lock(job->mutex);
            job->response.emplace(std::move(resp));
            job->done = true;
            job->cv.notify_all();
        }));
    }
    std::unique_lock job_lock(job->mutex);
    if (!job->cv.wait_for(job_lock, options.time_limit, [&] { return job->done; }))
        return fail("timeout", "The in-process call took too long.", 504);
    http::Response resp = std::move(*job->response);
    job_lock.unlock();

    // 6. a buffered reply only
    if (resp.kind() == http::Response::Kind::stream) return fail("unsupported", "Streaming routes cannot be called in-process.", 400);
    if (resp.kind() == http::Response::Kind::upgrade) return fail("unsupported", "WebSocket routes cannot be called in-process.", 400);
    DispatchReply out;
    out.status = resp.status();
    for (const auto& [k, v] : resp.headers().fields()) {
        if (text::iequals(k, "content-type")) out.content_type = v;
        out.headers.emplace_back(k, v);
    }
    if (resp.kind() == http::Response::Kind::file) {
        auto bytes = file_bytes(resp, options.max_reply_bytes);
        if (!bytes) return std::unexpected(bytes.error());
        out.body = std::move(*bytes);
    } else {
        if (resp.body().size() > options.max_reply_bytes)
            return fail("reply_too_large", "The reply is too large for an in-process call.", 413);
        out.body = resp.body();
    }
    return out;
}

}   // namespace astrala::app
