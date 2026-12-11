// A bounded queue between a thread that produces response pieces (an agent run, a model stream) and the connection
// thread that sends them (SSE or chunked). Push blocks while the queue is full (back-pressure up to the producer);
// once the client goes away or the server stops, push fails with "closed" so the producer can stop its work.
// Python reference: server.py _stream() (asyncio.Queue between the run task and the event generator).
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "astrala/base/result.hpp"
#include "astrala/http/response.hpp"

namespace astrala::http {

inline constexpr std::size_t kDefaultQueueItems = 256;
inline constexpr std::size_t kDefaultQueueBytes = 4 * 1024 * 1024;
inline constexpr std::chrono::milliseconds kQueuePollSlice{100};   // how often the sender checks the client

class StreamQueue {
public:
    // Use create(): the queue is shared by the producer thread and the response.
    [[nodiscard]] static std::shared_ptr<StreamQueue> create(std::size_t max_items = kDefaultQueueItems,
                                                             std::size_t max_bytes = kDefaultQueueBytes);
    StreamQueue(std::size_t max_items, std::size_t max_bytes) : max_items_(max_items), max_bytes_(max_bytes) {}

    // Queues one piece; blocks while full, at most `timeout`. Errors: "closed" (consumer gone or queue closed),
    // "timeout" (still full), "limit" (a single piece larger than max_bytes).
    [[nodiscard]] Status push(std::string piece, std::chrono::milliseconds timeout = std::chrono::seconds(30));
    // Producer side: no more pieces; the response ends once the queued ones are sent.
    void close() noexcept;
    // True once the sender stopped (client gone, server stopping, write failed).
    [[nodiscard]] bool consumer_gone() const noexcept;

    // The StreamProducer for Response::stream / Response::sse: sends pieces in order; after `keepalive` without a
    // piece sends `keepalive_text` (empty: none); ends when the queue is closed and drained (OK), or the client
    // disconnects / the server stops (marks the consumer gone; returns "closed").
    [[nodiscard]] static StreamProducer producer(std::shared_ptr<StreamQueue> queue,
                                                 std::chrono::milliseconds keepalive = std::chrono::seconds(15),
                                                 std::string keepalive_text = sse_comment("keep-alive"));

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    // Invariant (under mu_): bytes_ == sum of sizes in items_; once gone_ is set it stays set and items_ is cleared.
    std::deque<std::string> items_;
    std::size_t bytes_ = 0;
    std::size_t max_items_;
    std::size_t max_bytes_;
    bool closed_ = false;
    bool gone_ = false;
    void mark_gone() noexcept;
};

}   // namespace astrala::http
