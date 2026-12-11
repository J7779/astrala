// Test helpers for the ws library: an in-memory, bounded, bidirectional ByteStream pair; raw frame builders.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "astrala/base/stream.hpp"
#include "astrala/ws/frame.hpp"

namespace astrala::ws::testing {

// One direction of a pipe. Invariant (under mu): data.size() <= capacity; once closed, nothing more is queued.
struct Channel {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::byte> data;
    bool closed = false;
    std::size_t capacity = 64u * 1024u * 1024u;
};

class PipeEnd final : public ByteStream {
public:
    PipeEnd(std::shared_ptr<Channel> in, std::shared_ptr<Channel> out) : in_(std::move(in)), out_(std::move(out)) {}

    Result<std::size_t> read(std::span<std::byte> into) override {
        std::unique_lock lock(in_->mu);
        const auto ready = [&] { return !in_->data.empty() || in_->closed; };
        const auto timeout = read_timeout();
        if (timeout.count() == 0) {
            in_->cv.wait(lock, ready);
        } else if (!in_->cv.wait_for(lock, timeout, ready)) {
            return fail("timeout", "read timed out");
        }
        std::size_t n = 0;
        while (n < into.size() && !in_->data.empty()) {
            into[n++] = in_->data.front();
            in_->data.pop_front();
        }
        in_->cv.notify_all();
        return n;   // 0 when closed and drained
    }

    Status write(std::span<const std::byte> bytes) override {
        std::unique_lock lock(out_->mu);
        while (!bytes.empty()) {
            if (out_->closed) return fail("io", "pipe closed");
            if (out_->data.size() >= out_->capacity) {
                out_->cv.wait(lock, [&] { return out_->closed || out_->data.size() < out_->capacity; });
                continue;
            }
            const std::size_t room = out_->capacity - out_->data.size();
            const std::size_t n = bytes.size() < room ? bytes.size() : room;
            out_->data.insert(out_->data.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(n));
            bytes = bytes.subspan(n);
            out_->cv.notify_all();
        }
        return {};
    }

    void close() noexcept override {
        for (auto* c : {in_.get(), out_.get()}) {
            std::scoped_lock lock(c->mu);
            c->closed = true;
            c->cv.notify_all();
        }
    }

    void set_timeouts(std::chrono::milliseconds read, std::chrono::milliseconds) noexcept override {
        std::scoped_lock lock(in_->mu);
        read_ms_ = read;
    }

private:
    std::chrono::milliseconds read_timeout() const noexcept { return read_ms_; }   // called under in_->mu
    std::shared_ptr<Channel> in_;
    std::shared_ptr<Channel> out_;
    std::chrono::milliseconds read_ms_{0};   // guarded by in_->mu
};

inline std::pair<std::unique_ptr<PipeEnd>, std::unique_ptr<PipeEnd>> make_pipe() {
    auto a = std::make_shared<Channel>();
    auto b = std::make_shared<Channel>();
    return {std::make_unique<PipeEnd>(a, b), std::make_unique<PipeEnd>(b, a)};
}

inline std::vector<std::byte> bytes(std::initializer_list<int> values) {
    std::vector<std::byte> out;
    for (int v : values) out.push_back(std::byte{static_cast<std::uint8_t>(v)});
    return out;
}

inline std::vector<std::byte> bytes(std::string_view s) {
    const auto b = as_bytes(s);
    return {b.begin(), b.end()};
}

inline std::string str(std::span<const std::byte> b) {
    std::string out;
    for (auto x : b) out.push_back(static_cast<char>(x));
    return out;
}

// A frame with arbitrary header bits (for hostile tests): first byte as given, payload masked when `mask` is set.
inline std::vector<std::byte> raw_frame(std::uint8_t b0, std::string_view payload, bool mask) {
    std::vector<std::byte> out{std::byte{b0}};
    const std::uint64_t n = payload.size();
    const std::uint8_t m = mask ? 0x80 : 0;
    if (n <= 125) {
        out.push_back(std::byte{static_cast<std::uint8_t>(m | n)});
    } else if (n <= 0xFFFF) {
        out.push_back(std::byte{static_cast<std::uint8_t>(m | 126)});
        out.push_back(std::byte{static_cast<std::uint8_t>(n >> 8)});
        out.push_back(std::byte{static_cast<std::uint8_t>(n & 0xFF)});
    } else {
        out.push_back(std::byte{static_cast<std::uint8_t>(m | 127)});
        for (int s = 56; s >= 0; s -= 8) out.push_back(std::byte{static_cast<std::uint8_t>((n >> s) & 0xFF)});
    }
    const std::array<std::uint8_t, 4> key{0x12, 0x34, 0x56, 0x78};
    if (mask) for (auto k : key) out.push_back(std::byte{k});
    for (std::size_t i = 0; i < payload.size(); ++i) {
        auto c = static_cast<std::uint8_t>(payload[i]);
        if (mask) c = static_cast<std::uint8_t>(c ^ key[i % 4]);
        out.push_back(std::byte{c});
    }
    return out;
}

// Values (not references into temporaries) for CHECK_EQ.
template <class T>
std::string code_of(const Result<T>& r) { return r ? std::string("ok") : r.error().code; }
inline std::uint16_t close_code_of(const std::optional<Event>& e) { return e ? e->close_code : std::uint16_t{0}; }

inline void append(std::vector<std::byte>& to, const std::vector<std::byte>& more) { to.insert(to.end(), more.begin(), more.end()); }

}   // namespace astrala::ws::testing
