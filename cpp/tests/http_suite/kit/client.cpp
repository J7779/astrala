// Test kit: tests/client.py Client and the SSE / NDJSON parsers of tests/helpers.py.
#include "kit/client.hpp"

#include <format>
#include <stdexcept>

#include "kit/env.hpp"

namespace astrala::kit {

Decide always(std::string decision) {
    return [d = std::move(decision)](const Json&) { return d; };
}

Client::Client(std::string base, HttpOptions options) : http_(std::move(base), [&] {
    if (options.timeout == kDefaultTimeout) options.timeout = 600;   // httpx.Client(timeout=600)
    return options;
}()) {}

Json Client::get(std::string_view path, const RequestOptions& o) {
    auto r = http_.get(path, o);
    r.raise_for_status();
    return r.json();
}

Json Client::post(std::string_view path, const Json& body, const RequestOptions& o) {
    RequestOptions ro = o;
    ro.json = body.is_null() ? Json::object() : body;
    auto r = http_.post(path, ro);
    r.raise_for_status();
    return r.json();
}

Json Client::put(std::string_view path, const Json& body) {
    auto r = http_.put(path, {.json = body.is_null() ? Json::object() : body});
    r.raise_for_status();
    return r.json();
}

Json Client::del(std::string_view path) {
    auto r = http_.del(path);
    r.raise_for_status();
    return r.json();
}

Json Client::load(std::string_view model, double timeout) {
    (void)post("/api/models/load", obj({{"model", std::string(model)}}));
    const double t0 = now_s();
    while (now_s() - t0 < timeout) {
        Json st = get("/api/status");
        if (st["state"].str() == "ready" && st["model"].str() == model) {
            st.set("load_seconds", Json(static_cast<double>(static_cast<long long>((now_s() - t0) * 10)) / 10.0));
            return st;
        }
        if (st["state"].str() == "error") throw std::runtime_error(to_text(st["error"]));
        sleep_s(0.5);
    }
    throw std::runtime_error("model did not load");
}

ChatResult Client::chat(const Json& messages, const Json& body, const ChatOptions& o) {
    ChatResult out;
    out.request_id = o.request_id.value_or(uuid_hex());
    Json payload = obj({{"request_id", out.request_id}, {"messages", messages}});
    for (const auto& [k, v] : body.members()) payload.set(k, v);
    bool done = false;
    auto on_line = [&](std::string_view line) -> bool {
        if (!line.starts_with("data: ")) return true;
        Json ev = J(line.substr(6));
        out.events.push_back(ev);
        const std::string t = ev["type"].str();
        if (o.on_event) o.on_event(ev, *this);
        const bool parent = ev["parent"].truthy();
        if (parent) out.sub.push_back(ev);
        if (t == "text" && !parent) out.text += ev["text"].str();
        else if (t == "thinking" && !parent) out.thinking += ev["text"].str();
        else if (t == "tool_call") out.calls.push_back(ev);
        else if (t == "tool_result") out.results.push_back(ev);
        else if (t == "permission") {
            out.permissions.push_back(ev);
            const std::string d = o.decide ? o.decide(ev) : std::string("allow");
            if (!d.empty()) (void)post("/api/permission", obj({{"id", ev["id"]}, {"decision", d}}));
        } else if (t == "stats") out.stats.push_back(ev);
        else if (t == "error") out.errors.push_back(to_text(ev["message"]));
        else if (t == "notice") out.notices.push_back(to_text(ev["message"]));
        else if (t == "sources") for (const auto& s : ev["sources"].items()) out.sources.push_back(s);
        else if (t == "todos") out.todos = ev["todos"];
        else if (t == "topic") out.topic = ev;
        else if (t == "topic_state") out.topic_state = ev["state"].str();
        else if (t == "progress") ++out.progress;
        else if (t == "done") {
            done = true;
            return false;
        }
        return true;
    };
    int status = 0;
    std::string err_body;
    auto r = http_.stream_lines("POST", o.path, {.json = payload}, [&](std::string_view line) {
        if (status >= 400) {
            err_body.append(line);
            return true;
        }
        return on_line(line);
    }, [&](const Response& head) { status = head.status_code; });
    (void)done;
    if (r.status_code >= 400) throw HttpStatusError(r.status_code, err_body);
    out.status_code = r.status_code;
    return out;
}

std::vector<Json> sse_events(std::string_view body) {
    std::vector<Json> out;
    std::size_t pos = 0;
    while (pos <= body.size()) {
        auto nl = body.find('\n', pos);
        std::string_view line = body.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.starts_with("data: ")) {
            std::string_view d = line.substr(6);
            std::string_view trimmed = d;
            while (!trimmed.empty() && trimmed.back() == ' ') trimmed.remove_suffix(1);
            while (!trimmed.empty() && trimmed.front() == ' ') trimmed.remove_prefix(1);
            if (trimmed != "[DONE]") out.push_back(J(d));
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return out;
}

std::vector<Json> ndjson_lines(std::string_view body) {
    std::vector<Json> out;
    std::size_t pos = 0;
    while (pos < body.size()) {
        auto nl = body.find('\n', pos);
        std::string_view line = body.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (!line.empty()) out.push_back(J(line));
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return out;
}

std::vector<SseFrame> sse_frames(std::string_view body) {
    std::vector<SseFrame> out;
    SseFrame cur;
    bool any = false;
    std::size_t pos = 0;
    while (pos <= body.size()) {
        auto nl = body.find('\n', pos);
        std::string_view line = body.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty()) {
            if (any) out.push_back(std::move(cur));
            cur = {};
            any = false;
        } else if (!line.starts_with(":")) {
            const auto c = line.find(':');
            std::string_view field = line.substr(0, c), value = c == std::string_view::npos ? "" : line.substr(c + 1);
            if (value.starts_with(' ')) value.remove_prefix(1);
            if (field == "data") cur.data += (cur.data.empty() && !any ? "" : (any && field == "data" && !cur.data.empty() ? "\n" : "")) + std::string(value);
            else if (field == "event") cur.event = value;
            else if (field == "id") cur.id = value;
            any = true;
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    if (any) out.push_back(std::move(cur));
    return out;
}

std::string uuid_hex() {
    std::string h = random_hex(16);
    h[12] = '4';                                           // version 4
    h[16] = "89ab"[static_cast<unsigned char>(h[16]) % 4];   // variant 10xx
    return h;
}

}   // namespace astrala::kit
