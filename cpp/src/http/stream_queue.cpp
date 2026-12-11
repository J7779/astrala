// Bounded queue feeding a streamed response. Python reference: server.py _stream() — the run task puts events on an
// asyncio.Queue, the response generator takes them, and the run is cancelled when the client goes away.
#include "astrala/http/stream_queue.hpp"

namespace astrala::http {

std::shared_ptr<StreamQueue> StreamQueue::create(std::size_t max_items, std::size_t max_bytes) {
    return std::make_shared<StreamQueue>(max_items == 0 ? 1 : max_items, max_bytes == 0 ? 1 : max_bytes);
}

Status StreamQueue::push(std::string piece, std::chrono::milliseconds timeout) {
    if (piece.size() > max_bytes_) return fail("limit", "Stream piece too large.");
    std::unique_lock lock(mu_);
    const bool ok = cv_.wait_for(lock, timeout, [&] {
        return gone_ || closed_ || (items_.size() < max_items_ && bytes_ + piece.size() <= max_bytes_);
    });
    if (gone_ || closed_) return fail("closed", "The stream is closed.");
    if (!ok) return fail("timeout", "The stream is not being read.");
    bytes_ += piece.size();
    items_.push_back(std::move(piece));
    lock.unlock();
    cv_.notify_all();
    return {};
}

void StreamQueue::close() noexcept {
    {
        std::lock_guard g(mu_);
        closed_ = true;
    }
    cv_.notify_all();
}

bool StreamQueue::consumer_gone() const noexcept {
    std::lock_guard g(mu_);
    return gone_;
}

void StreamQueue::mark_gone() noexcept {
    {
        std::lock_guard g(mu_);
        gone_ = true;
        items_.clear();
        bytes_ = 0;
    }
    cv_.notify_all();
}

StreamProducer StreamQueue::producer(std::shared_ptr<StreamQueue> queue, std::chrono::milliseconds keepalive,
                                     std::string keepalive_text) {
    return [q = std::move(queue), keepalive, text = std::move(keepalive_text)](StreamWriter& w) -> Status {
        auto last = std::chrono::steady_clock::now();
        for (;;) {
            std::string piece;
            bool have = false;
            bool finished = false;
            {
                std::unique_lock lock(q->mu_);
                q->cv_.wait_for(lock, kQueuePollSlice, [&] { return !q->items_.empty() || q->closed_; });
                if (!q->items_.empty()) {
                    piece = std::move(q->items_.front());
                    q->items_.pop_front();
                    q->bytes_ -= piece.size();
                    have = true;
                } else if (q->closed_) {
                    finished = true;
                }
            }
            if (have) {
                q->cv_.notify_all();   // room for the producer
                if (auto st = w.write(piece); !st) {
                    q->mark_gone();
                    return st;
                }
                last = std::chrono::steady_clock::now();
                continue;
            }
            if (finished) return {};
            if (w.stop_requested() || !w.client_connected()) {
                q->mark_gone();
                return fail("closed", "Client disconnected.");
            }
            if (!text.empty() && keepalive.count() > 0 && std::chrono::steady_clock::now() - last >= keepalive) {
                if (auto st = w.write(text); !st) {
                    q->mark_gone();
                    return st;
                }
                last = std::chrono::steady_clock::now();
            }
        }
    };
}

}   // namespace astrala::http
