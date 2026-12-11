// JSON-RPC 2.0 framing for MCP. Python reference: the mcp SDK message types used by astrala/mcp_manager.py,
// astrala/mcpx.py and astrala/mcp_server.py (_err).
#include "astrala/feat_mcp/jsonrpc.hpp"

#include <utility>

namespace astrala::feat_mcp {
namespace {

Result<RpcMessage> invalid(std::string_view why) { return fail("invalid", std::string(why), 502); }

bool valid_id(const Json& id) noexcept {
    if (id.is_int()) return true;
    if (id.is_string()) return id.str().size() <= kMaxIdBytes;
    return false;
}

}   // namespace

Result<RpcMessage> classify(const Json& v) {
    if (v.is_array()) return invalid("batches are not supported");
    if (!v.is_object()) return invalid("a JSON-RPC message must be an object");
    const Json* version = v.find("jsonrpc");
    if (version == nullptr || !version->is_string() || version->str() != "2.0") return invalid("jsonrpc must be \"2.0\"");
    RpcMessage m;
    const Json* method = v.find("method");
    const Json* id = v.find("id");
    if (method != nullptr) {
        if (!method->is_string() || method->str().empty() || method->str().size() > kMaxMethodBytes)
            return invalid("method must be a short string");
        if (v.contains("result") || v.contains("error")) return invalid("a request carries no result or error");
        m.method = method->str();
        if (const Json* p = v.find("params"); p != nullptr && !p->is_null()) {
            if (!p->is_object() && !p->is_array()) return invalid("params must be an object or an array");
            m.params = *p;
        }
        if (id == nullptr) {
            m.kind = MessageKind::notification;
            return m;
        }
        if (!valid_id(*id)) return invalid("id must be an integer or a string");
        m.kind = MessageKind::request;
        m.id = *id;
        return m;
    }
    const bool has_result = v.contains("result");
    const Json* error = v.find("error");
    if (has_result == (error != nullptr)) return invalid("a response carries exactly one of result and error");
    if (id == nullptr) return invalid("a response needs an id");
    if (has_result) {
        if (!valid_id(*id)) return invalid("id must be an integer or a string");
        m.kind = MessageKind::response;
        m.id = *id;
        m.result = v["result"];
        return m;
    }
    if (!id->is_null() && !valid_id(*id)) return invalid("id must be an integer, a string or null");
    if (!error->is_object()) return invalid("error must be an object");
    const Json& code = (*error)["code"];
    const Json& message = (*error)["message"];
    if (!code.is_int() || !message.is_string()) return invalid("error needs an integer code and a message");
    m.kind = MessageKind::error_response;
    m.id = *id;
    m.error_code = code.int_or(0);
    m.error_message = message.str();
    if (const Json* d = error->find("data")) m.error_data = *d;
    return m;
}

Result<RpcMessage> parse_message(std::string_view text) {
    if (text.size() > kMaxMessageBytes) return fail("limit", "The MCP server sent a message that is too large.", 502);
    Json::ParseOptions o;
    o.max_depth = kMaxMessageDepth;
    o.max_bytes = kMaxMessageBytes;
    auto v = Json::parse(text, o);
    if (!v) return fail("parse", v.error().message, 502);
    return classify(*v);
}

std::string request_text(std::int64_t id, std::string_view method, const Json& params) {
    Json m = Json::object({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}});
    if (!params.is_null()) m.set("params", params);
    return m.dump();
}

std::string notification_text(std::string_view method, const Json& params) {
    Json m = Json::object({{"jsonrpc", "2.0"}, {"method", method}});
    if (!params.is_null()) m.set("params", params);
    return m.dump();
}

std::string response_text(const Json& id, const Json& result) {
    return Json::object({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}).dump();
}

std::string error_text(const Json& id, std::int64_t code, std::string_view message) {
    return Json::object({{"jsonrpc", "2.0"}, {"id", id},
                         {"error", Json::object({{"code", code}, {"message", message}})}}).dump();
}

std::string answer_server_request(const RpcMessage& request) {
    if (request.method == "ping") return response_text(request.id, Json::object());
    return error_text(request.id, -32601, "Method not found");
}

// ------------------------------------------------------------------------------------------------ PendingCalls

std::int64_t PendingCalls::next_id() noexcept {
    std::lock_guard lock(mu_);
    return ++next_;
}

Status PendingCalls::expect(std::int64_t id) {
    std::lock_guard lock(mu_);
    if (closed_) return std::unexpected(*closed_);
    if (slots_.size() >= kMaxPendingCalls) return fail("limit", "Too many calls are waiting for this MCP server.", 503);
    slots_.try_emplace(id);
    return {};
}

bool PendingCalls::deliver(const RpcMessage& response) {
    std::lock_guard lock(mu_);
    if (!response.id.is_int()) {   // the client only sends integer ids
        ++dropped_;
        return false;
    }
    auto it = slots_.find(response.id.int_or(0));
    if (it == slots_.end() || it->second.done) {
        ++dropped_;
        return false;
    }
    it->second.done = true;
    if (response.kind == MessageKind::response) {
        it->second.value = response.result;
    } else {
        std::string msg = response.error_message.substr(0, 2000);
        it->second.value = fail("rpc", msg.empty() ? std::string("The MCP server returned an error.") : msg, 502);
    }
    cv_.notify_all();
    return true;
}

Result<Json> PendingCalls::wait(std::int64_t id, std::chrono::milliseconds timeout, std::stop_token stop) {
    std::unique_lock lock(mu_);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        auto it = slots_.find(id);
        if (it == slots_.end()) return fail("invalid", "No such call.", 500);
        if (it->second.done) {
            Result<Json> out = std::move(it->second.value);
            slots_.erase(it);
            return out;
        }
        if (closed_) {
            slots_.erase(it);
            return std::unexpected(*closed_);
        }
        if (stop.stop_requested()) {
            slots_.erase(it);
            return fail("cancelled", "The call was cancelled.", 499);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            slots_.erase(it);
            return fail("timeout", "The MCP server did not answer in time.", 504);
        }
        (void)cv_.wait_until(lock, stop, deadline, [this, id] {
            auto i = slots_.find(id);
            return i == slots_.end() || i->second.done || closed_.has_value();
        });
    }
}

void PendingCalls::forget(std::int64_t id) noexcept {
    std::lock_guard lock(mu_);
    slots_.erase(id);
}

void PendingCalls::fail_all(const Error& error) {
    std::lock_guard lock(mu_);
    if (!closed_) closed_ = error;
    cv_.notify_all();
}

std::size_t PendingCalls::dropped() const noexcept {
    std::lock_guard lock(mu_);
    return dropped_;
}

}   // namespace astrala::feat_mcp
