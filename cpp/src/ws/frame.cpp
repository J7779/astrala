// WebSocket framing, RFC 6455 section 5 (implemented from the RFC text).
// Python reference: none - the Python app serves no WebSocket (astrala/lanserve.py refuses upgrades with 1008,
// astrala/browser_tool.py closes page WebSockets); this library is new infrastructure for the C++ core.
#include "astrala/ws/frame.hpp"

#include <cstdlib>
#include <utility>

#include "random.hpp"

namespace astrala::ws {

namespace {

constexpr std::byte kFin{0x80};
constexpr std::byte kRsvBits{0x70};
constexpr std::byte kOpcodeBits{0x0F};
constexpr std::byte kMaskBit{0x80};
constexpr std::byte kLenBits{0x7F};
constexpr std::uint8_t kLen16 = 126;
constexpr std::uint8_t kLen64 = 127;

[[nodiscard]] bool is_control(Opcode op) noexcept { return (std::to_underlying(op) & 0x8u) != 0; }

[[nodiscard]] bool known_opcode(std::uint8_t v) noexcept {
    return v == 0x0 || v == 0x1 || v == 0x2 || v == 0x8 || v == 0x9 || v == 0xA;
}

[[nodiscard]] std::uint8_t u8(std::byte b) noexcept { return std::to_integer<std::uint8_t>(b); }

}   // namespace

std::span<const std::byte> as_bytes(std::string_view text) noexcept {
    return std::as_bytes(std::span<const char>(text.data(), text.size()));
}

bool close_code_sendable(std::uint16_t code) noexcept {
    return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999);
}

std::uint16_t close_code_for(const Error& error) noexcept {
    if (error.code == "protocol") return kCloseProtocolError;
    if (error.code == "invalid_utf8") return kCloseInvalidPayload;
    if (error.code == "limit") return kCloseTooBig;
    return kCloseInternalError;
}

// ---------------------------------------------------------------- UTF-8

bool Utf8Validator::feed(std::span<const std::byte> bytes) noexcept {
    if (!ok_) return false;
    for (const std::byte raw : bytes) {
        const std::uint8_t b = u8(raw);
        if (need_ == 0) {
            if (b < 0x80) continue;
            lo_ = 0x80;
            hi_ = 0xBF;
            if (b >= 0xC2 && b <= 0xDF) {
                need_ = 1;
            } else if (b == 0xE0) {
                need_ = 2;
                lo_ = 0xA0;
            } else if ((b >= 0xE1 && b <= 0xEC) || b == 0xEE || b == 0xEF) {
                need_ = 2;
            } else if (b == 0xED) {
                need_ = 2;
                hi_ = 0x9F;   // no surrogates
            } else if (b == 0xF0) {
                need_ = 3;
                lo_ = 0x90;
            } else if (b >= 0xF1 && b <= 0xF3) {
                need_ = 3;
            } else if (b == 0xF4) {
                need_ = 3;
                hi_ = 0x8F;   // nothing above U+10FFFF
            } else {
                ok_ = false;
                return false;
            }
        } else {
            if (b < lo_ || b > hi_) {
                ok_ = false;
                return false;
            }
            --need_;
            lo_ = 0x80;
            hi_ = 0xBF;
        }
    }
    return true;
}

bool valid_utf8(std::string_view text) noexcept {
    Utf8Validator v;
    return v.feed(as_bytes(text)) && v.complete();
}

// ---------------------------------------------------------------- decoder

Status Decoder::failed(std::string code, std::string message) {
    error_ = Error{std::move(code), std::move(message), 0};
    return std::unexpected(*error_);
}

Status Decoder::header_byte(std::byte b) {
    header_[header_len_++] = b;
    if (header_len_ == 1) {
        if ((b & kRsvBits) != std::byte{0}) return failed("protocol", "reserved bits set (no extension negotiated)");
        const std::uint8_t op = u8(b & kOpcodeBits);
        if (!known_opcode(op)) return failed("protocol", "unknown opcode");
        opcode_ = static_cast<Opcode>(op);
        fin_ = (b & kFin) != std::byte{0};
        if (is_control(opcode_)) {
            if (!fin_) return failed("protocol", "fragmented control frame");
        } else if (opcode_ == Opcode::continuation) {
            if (!message_open_) return failed("protocol", "continuation frame without a message");
        } else if (message_open_) {
            return failed("protocol", "new data message inside a fragmented message");
        }
        return {};
    }
    if (header_len_ == 2) {
        masked_ = (b & kMaskBit) != std::byte{0};
        if (role_ == Role::server && !masked_) return failed("protocol", "client frame not masked");
        if (role_ == Role::client && masked_) return failed("protocol", "server frame masked");
        const std::uint8_t len7 = u8(b & kLenBits);
        if (is_control(opcode_) && len7 > kMaxControlPayload) return failed("protocol", "control frame too long");
        std::size_t extra = masked_ ? 4 : 0;
        if (len7 == kLen16) extra += 2;
        if (len7 == kLen64) extra += 8;
        header_need_ = 2 + extra;
        return {};
    }
    return {};
}

Status Decoder::start_payload() {
    const std::uint8_t len7 = u8(header_[1] & kLenBits);
    std::size_t pos = 2;
    std::uint64_t length = len7;
    if (len7 == kLen16) {
        length = (std::uint64_t{u8(header_[2])} << 8) | u8(header_[3]);
        pos = 4;
        if (length < kLen16) return failed("protocol", "length not in its shortest form");
    } else if (len7 == kLen64) {
        length = 0;
        for (std::size_t i = 0; i < 8; ++i) length = (length << 8) | u8(header_[2 + i]);
        pos = 10;
        if ((length >> 63) != 0) return failed("protocol", "64-bit length with the top bit set");
        if (length <= 0xFFFF) return failed("protocol", "length not in its shortest form");
    }
    if (masked_) {
        for (std::size_t i = 0; i < 4; ++i) mask_[i] = header_[pos + i];
    }
    if (length > limits_.max_frame_payload) return failed("limit", "frame larger than the limit");
    if (!is_control(opcode_)) {
        const std::uint64_t have = opcode_ == Opcode::continuation ? message_.size() : 0;
        std::uint64_t total = 0;
        if (__builtin_add_overflow(have, length, &total) || total > limits_.max_message)
            return failed("limit", "message larger than the limit");
        if (opcode_ != Opcode::continuation) {
            message_open_ = true;
            message_text_ = opcode_ == Opcode::text;
            message_.clear();
            utf8_.reset();
        }
        // total <= max_message was checked; reserve only what this frame announces, capped, so a lying peer that
        // never sends the payload costs little.
        constexpr std::uint64_t kReserveCap = 1u << 20;
        const std::uint64_t want = total < kReserveCap ? total : kReserveCap;
        if (std::in_range<std::size_t>(want) && want > message_.capacity()) message_.reserve(static_cast<std::size_t>(want));
    } else {
        control_.clear();
    }
    remaining_ = length;
    mask_pos_ = 0;
    in_payload_ = true;
    return {};
}

Result<std::optional<Event>> Decoder::finish_frame() {
    in_payload_ = false;
    header_len_ = 0;
    header_need_ = 2;
    if (is_control(opcode_)) {
        Event ev;
        if (opcode_ == Opcode::ping) {
            ev.kind = Event::Kind::ping;
            ev.data = std::move(control_);
        } else if (opcode_ == Opcode::pong) {
            ev.kind = Event::Kind::pong;
            ev.data = std::move(control_);
        } else {
            ev.kind = Event::Kind::close;
            if (control_.empty()) {
                ev.close_code = kCloseNoStatus;
            } else if (control_.size() == 1) {
                (void)failed("protocol", "close frame with a 1-byte payload");
                return std::unexpected(*error_);
            } else {
                const auto code = static_cast<std::uint16_t>((std::uint16_t{static_cast<unsigned char>(control_[0])} << 8) |
                                                             static_cast<unsigned char>(control_[1]));
                if (!close_code_sendable(code)) {
                    (void)failed("protocol", "invalid close code");
                    return std::unexpected(*error_);
                }
                ev.close_code = code;
                ev.data = control_.substr(2);
                if (!valid_utf8(ev.data)) {
                    (void)failed("invalid_utf8", "close reason is not UTF-8");
                    return std::unexpected(*error_);
                }
            }
        }
        control_.clear();
        return std::optional<Event>(std::move(ev));
    }
    if (!fin_) return std::optional<Event>();
    if (message_text_ && !utf8_.complete()) {
        (void)failed("invalid_utf8", "text message is not UTF-8");
        return std::unexpected(*error_);
    }
    Event ev;
    ev.kind = message_text_ ? Event::Kind::text : Event::Kind::binary;
    ev.data = std::move(message_);
    message_ = std::string();
    message_open_ = false;
    return std::optional<Event>(std::move(ev));
}

Result<Decoder::Step> Decoder::advance(std::span<const std::byte> input) {
    if (error_) return std::unexpected(*error_);
    Step step;
    while (true) {
        if (!in_payload_) {
            while (header_len_ < header_need_) {
                if (step.consumed == input.size()) return step;
                if (auto s = header_byte(input[step.consumed]); !s) return std::unexpected(s.error());
                ++step.consumed;
            }
            if (auto s = start_payload(); !s) return std::unexpected(s.error());
        }
        // payload bytes
        const std::size_t avail = input.size() - step.consumed;
        const std::size_t take = std::cmp_less(remaining_, avail) ? static_cast<std::size_t>(remaining_) : avail;
        if (take > 0) {
            const auto chunk = input.subspan(step.consumed, take);
            std::string& sink = is_control(opcode_) ? control_ : message_;
            const std::size_t start = sink.size();
            sink.resize(start + take);
            for (std::size_t i = 0; i < take; ++i) {
                std::byte b = chunk[i];
                if (masked_) b ^= mask_[static_cast<std::size_t>((mask_pos_ + i) & 3u)];
                sink[start + i] = static_cast<char>(b);
            }
            mask_pos_ += take;
            remaining_ -= take;
            step.consumed += take;
            if (!is_control(opcode_) && message_text_) {
                if (!utf8_.feed(as_bytes(std::string_view(sink).substr(start)))) {
                    (void)failed("invalid_utf8", "text message is not UTF-8");
                    return std::unexpected(*error_);
                }
            }
        }
        if (remaining_ > 0) return step;
        auto done = finish_frame();
        if (!done) return std::unexpected(done.error());
        if (*done) {
            step.event = std::move(**done);
            return step;
        }
    }
}

// ---------------------------------------------------------------- encoder

Result<std::vector<std::byte>> encode_frame(Opcode opcode, bool fin, std::span<const std::byte> payload,
                                            const std::optional<MaskKey>& mask) {
    if (!known_opcode(std::to_underlying(opcode))) return fail("invalid", "undefined opcode");
    if (is_control(opcode) && (payload.size() > kMaxControlPayload || !fin))
        return fail("invalid", "control frames are final and at most 125 bytes");
    std::vector<std::byte> out;
    std::size_t total = 0;
    if (__builtin_add_overflow(payload.size(), kMaxFrameHeader, &total)) return fail("limit", "payload too large");
    out.reserve(total);
    out.push_back(std::byte{static_cast<std::uint8_t>((fin ? 0x80u : 0u) | std::to_underlying(opcode))});
    const std::byte mask_bit = mask ? kMaskBit : std::byte{0};
    const std::uint64_t n = payload.size();
    if (n <= kMaxControlPayload) {
        out.push_back(mask_bit | std::byte{static_cast<std::uint8_t>(n)});
    } else if (n <= 0xFFFF) {
        out.push_back(mask_bit | std::byte{kLen16});
        out.push_back(std::byte{static_cast<std::uint8_t>(n >> 8)});
        out.push_back(std::byte{static_cast<std::uint8_t>(n & 0xFFu)});
    } else {
        out.push_back(mask_bit | std::byte{kLen64});
        for (int shift = 56; shift >= 0; shift -= 8) out.push_back(std::byte{static_cast<std::uint8_t>((n >> shift) & 0xFFu)});
    }
    if (mask) {
        out.insert(out.end(), mask->begin(), mask->end());
        for (std::size_t i = 0; i < payload.size(); ++i) out.push_back(payload[i] ^ (*mask)[i & 3u]);
    } else {
        out.insert(out.end(), payload.begin(), payload.end());
    }
    return out;
}

Result<std::string> close_payload(std::uint16_t code, std::string_view reason) {
    if (!close_code_sendable(code)) return fail("invalid", "close code may not be sent");
    if (reason.size() > kMaxCloseReason) return fail("invalid", "close reason longer than 123 bytes");
    if (!valid_utf8(reason)) return fail("invalid", "close reason is not UTF-8");
    std::string out;
    out.push_back(static_cast<char>(code >> 8));
    out.push_back(static_cast<char>(code & 0xFFu));
    out.append(reason);
    return out;
}

MaskKey random_mask() noexcept {
    MaskKey key{};
    random_bytes(key);
    return key;
}

}   // namespace astrala::ws
