// Port of the stream reading in astrala/providers/openai_compat.py (resp.aiter_lines(); `data:` lines;
// line[5:].strip(); "[DONE]"; Ollama NDJSON lines) and of the SSE framing the MCP client (mcp.client.sse /
// streamable_http via httpx-sse) relies on (WHATWG HTML "server-sent events" parsing rules).
// Difference from httpx: lines split at \n, \r\n and \r only (httpx's str.splitlines also splits at U+2028 and
// other Unicode separators, which can appear raw inside JSON strings).
#include "astrala/netclient/sse.hpp"

#include <charconv>

namespace astrala::netclient {

Result<bool> LineSplitter::feed(std::string_view chunk, const std::function<bool(std::string_view)>& on_line) {
    std::size_t i = 0;
    if (after_cr_ && !chunk.empty() && chunk.front() == '\n') i = 1;   // the '\n' of a "\r\n" split across chunks
    after_cr_ = false;
    while (i < chunk.size()) {
        const auto pos = chunk.find_first_of("\r\n", i);
        if (pos == std::string_view::npos) {
            if (partial_.size() + (chunk.size() - i) > max_line_) return fail("limit", "A line of the stream is too long.");
            partial_.append(chunk.substr(i));
            break;
        }
        const auto piece = chunk.substr(i, pos - i);
        if (partial_.size() + piece.size() > max_line_) return fail("limit", "A line of the stream is too long.");
        bool go = true;
        if (partial_.empty()) {
            go = on_line(piece);
        } else {
            partial_.append(piece);
            const std::string full = std::move(partial_);
            partial_.clear();
            go = on_line(full);
        }
        i = pos + 1;
        if (chunk[pos] == '\r') {
            if (i < chunk.size() && chunk[i] == '\n') {
                ++i;
            } else if (i == chunk.size()) {
                after_cr_ = true;
            }
        }
        if (!go) return false;
    }
    return true;
}

Result<bool> LineSplitter::finish(const std::function<bool(std::string_view)>& on_line) {
    after_cr_ = false;
    if (partial_.empty()) return true;
    const std::string last = std::move(partial_);
    partial_.clear();
    return on_line(last);
}

Result<bool> SseParser::line(std::string_view l, const std::function<bool(const SseEvent&)>& on_event) {
    if (!bom_checked_) {
        bom_checked_ = true;
        if (l.starts_with("\xEF\xBB\xBF")) l.remove_prefix(3);
    }
    if (l.empty()) {   // dispatch
        if (!has_data_) {
            current_ = SseEvent{};
            return true;
        }
        current_.id = last_id_;
        const SseEvent ev = std::move(current_);
        current_ = SseEvent{};
        has_data_ = false;
        return on_event(ev);
    }
    if (l.front() == ':') return true;   // comment
    std::string_view field = l, value;
    if (const auto colon = l.find(':'); colon != std::string_view::npos) {
        field = l.substr(0, colon);
        value = l.substr(colon + 1);
        if (value.starts_with(' ')) value.remove_prefix(1);
    }
    if (field == "data") {
        if (current_.data.size() + value.size() + 1 > kMaxEventBytes) return fail("limit", "An event of the stream is too large.");
        if (has_data_) current_.data.push_back('\n');
        current_.data.append(value);
        has_data_ = true;
    } else if (field == "event") {
        current_.event = value.empty() ? std::string("message") : std::string(value);
    } else if (field == "id") {
        if (value.find('\0') == std::string_view::npos) last_id_ = std::string(value);
    } else if (field == "retry") {
        long v = 0;
        const auto [p, ec] = std::from_chars(value.data(), value.data() + value.size(), v);
        if (ec == std::errc() && p == value.data() + value.size() && !value.empty() && value.front() != '-') current_.retry = v;
    }
    return true;   // unknown fields are ignored
}

Result<bool> SseParser::feed(std::string_view chunk, const std::function<bool(const SseEvent&)>& on_event) {
    std::optional<Error> err;
    auto r = lines_.feed(chunk, [&](std::string_view l) {
        auto ok = line(l, on_event);
        if (!ok) {
            err = ok.error();
            return false;
        }
        return *ok;
    });
    if (err) return std::unexpected(*err);
    return r;
}

Result<bool> SseParser::finish(const std::function<bool(const SseEvent&)>& on_event) {
    std::optional<Error> err;
    auto r = lines_.finish([&](std::string_view l) {
        auto ok = line(l, on_event);
        if (!ok) {
            err = ok.error();
            return false;
        }
        return *ok;
    });
    current_ = SseEvent{};   // an unterminated event is dropped
    has_data_ = false;
    if (err) return std::unexpected(*err);
    return r;
}

Result<bool> SseDataLines::line(std::string_view l, const std::function<bool(std::string_view)>& on_data) {
    if (done_) return false;
    if (!l.starts_with("data:")) return true;
    std::string_view data = l.substr(5);
    constexpr std::string_view kWs = " \t\r\n\v\f";
    const auto b = data.find_first_not_of(kWs);
    data = b == std::string_view::npos ? std::string_view() : data.substr(b, data.find_last_not_of(kWs) - b + 1);
    if (data == "[DONE]") {
        done_ = true;
        return false;
    }
    return on_data(data);
}

Result<bool> SseDataLines::feed(std::string_view chunk, const std::function<bool(std::string_view)>& on_data) {
    if (done_) return false;
    return lines_.feed(chunk, [&](std::string_view l) { return *line(l, on_data); });
}

Result<bool> SseDataLines::finish(const std::function<bool(std::string_view)>& on_data) {
    if (done_) return false;
    return lines_.finish([&](std::string_view l) { return *line(l, on_data); });
}

}   // namespace astrala::netclient
