// WebSocket framing (RFC 6455 section 5): an incremental frame decoder that assembles messages, a frame encoder and an
// incremental UTF-8 validator. Pure functions and classes, no I/O. No extensions are supported: any reserved bit set
// is a protocol error and `permessage-deflate` is never negotiated.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "astrala/base/result.hpp"

namespace astrala::ws {

// ---- limits (named, configurable through Limits)
inline constexpr std::size_t kMaxControlPayload = 125;                 // RFC 6455 5.5
inline constexpr std::size_t kMaxCloseReason = kMaxControlPayload - 2; // 123 bytes after the 2-byte code
inline constexpr std::uint64_t kDefaultMaxFramePayload = 16u * 1024u * 1024u;
inline constexpr std::uint64_t kDefaultMaxMessage = 16u * 1024u * 1024u;
inline constexpr std::size_t kMaxFrameHeader = 14;                     // 2 + 8 (length) + 4 (mask)

// ---- close codes (RFC 6455 7.4.1)
inline constexpr std::uint16_t kCloseNormal = 1000;
inline constexpr std::uint16_t kCloseGoingAway = 1001;
inline constexpr std::uint16_t kCloseProtocolError = 1002;
inline constexpr std::uint16_t kCloseUnsupported = 1003;
inline constexpr std::uint16_t kCloseNoStatus = 1005;        // never sent; reported when a close frame had no code
inline constexpr std::uint16_t kCloseAbnormal = 1006;        // never sent; reported when the stream ended without a close
inline constexpr std::uint16_t kCloseInvalidPayload = 1007;
inline constexpr std::uint16_t kClosePolicy = 1008;
inline constexpr std::uint16_t kCloseTooBig = 1009;
inline constexpr std::uint16_t kCloseInternalError = 1011;

struct Limits {
    std::uint64_t max_frame_payload = kDefaultMaxFramePayload;   // a frame whose length field is larger is refused (1009)
    std::uint64_t max_message = kDefaultMaxMessage;              // a message whose fragments add up to more is refused (1009)
};

enum class Opcode : std::uint8_t { continuation = 0x0, text = 0x1, binary = 0x2, close = 0x8, ping = 0x9, pong = 0xA };

// Which side of the connection this endpoint is: a server requires masked frames from the peer and sends unmasked
// frames; a client the other way round.
enum class Role { server, client };

using MaskKey = std::array<std::byte, 4>;

// True for close codes an endpoint may put on the wire: 1000-1003, 1007-1014, 3000-4999.
[[nodiscard]] bool close_code_sendable(std::uint16_t code) noexcept;

// The close code to send for an error returned by Decoder::advance: "protocol" -> 1002, "invalid_utf8" -> 1007,
// "limit" -> 1009, anything else -> 1011.
[[nodiscard]] std::uint16_t close_code_for(const Error& error) noexcept;

// Incremental UTF-8 validator (RFC 3629: no overlong forms, no surrogates, nothing above U+10FFFF). Fails at the
// first byte that cannot start or continue a valid sequence, so a split sequence across feeds is fine.
class Utf8Validator {
public:
    // Feeds more bytes; false as soon as the input so far cannot be a prefix of valid UTF-8 (sticky).
    [[nodiscard]] bool feed(std::span<const std::byte> bytes) noexcept;
    // True when the bytes fed so far are complete, valid UTF-8 (no sequence left open).
    [[nodiscard]] bool complete() const noexcept { return ok_ && need_ == 0; }
    void reset() noexcept { *this = Utf8Validator{}; }

private:
    bool ok_ = true;
    std::uint8_t need_ = 0;     // continuation bytes still expected
    std::uint8_t lo_ = 0x80;    // allowed range of the next continuation byte
    std::uint8_t hi_ = 0xBF;
};

// True when the whole of text is valid UTF-8.
[[nodiscard]] bool valid_utf8(std::string_view text) noexcept;

// One complete event decoded from the stream: a whole data message, or a control frame.
struct Event {
    enum class Kind { text, binary, ping, pong, close };
    Kind kind = Kind::binary;
    std::string data;              // message payload, control payload, or the close reason (validated UTF-8)
    std::uint16_t close_code = 0;  // for close: the code, or kCloseNoStatus when the frame had no payload
};

// Incremental decoder: give it bytes as they arrive; it validates every frame header before reading the payload
// (masking per role, reserved bits, opcodes, control frame rules, length limits before allocating), unmasks, checks
// text UTF-8 as fragments arrive and returns one event at a time. After an error the decoder stays failed.
class Decoder {
public:
    struct Step {
        std::size_t consumed = 0;          // bytes of the input used; the caller passes the rest next time
        std::optional<Event> event;        // set when a message or control frame completed
    };

    // A decoder for the given local role (Role::server expects masked frames).
    explicit Decoder(Role local, Limits limits = {}) noexcept : role_(local), limits_(limits) {}

    // Consumes input up to and including the end of the next complete event. Errors (sticky): code "protocol",
    // "invalid_utf8" or "limit"; map them to a close code with close_code_for().
    [[nodiscard]] Result<Step> advance(std::span<const std::byte> input);

    // True while a fragmented data message has started and not finished.
    [[nodiscard]] bool in_message() const noexcept { return message_open_; }

private:
    [[nodiscard]] Status header_byte(std::byte b);
    [[nodiscard]] Status start_payload();
    [[nodiscard]] Result<std::optional<Event>> finish_frame();
    Status failed(std::string code, std::string message);

    Role role_;
    Limits limits_;
    std::optional<Error> error_;
    // header being collected
    std::array<std::byte, kMaxFrameHeader> header_{};
    std::size_t header_len_ = 0;
    std::size_t header_need_ = 2;
    // current frame
    bool in_payload_ = false;
    bool fin_ = false;
    Opcode opcode_ = Opcode::continuation;
    bool masked_ = false;
    MaskKey mask_{};
    std::uint64_t remaining_ = 0;
    std::uint64_t mask_pos_ = 0;
    std::string control_;              // payload of the current control frame (<= 125 bytes)
    // current data message
    bool message_open_ = false;
    bool message_text_ = false;
    std::string message_;
    Utf8Validator utf8_;
};

// Encodes one frame. The payload is masked with `mask` when given (a client must pass one, a server must not).
// Fails ("invalid") for a control frame with more than 125 bytes or not final, or an opcode that is not defined.
[[nodiscard]] Result<std::vector<std::byte>> encode_frame(Opcode opcode, bool fin, std::span<const std::byte> payload,
                                                          const std::optional<MaskKey>& mask);

// The payload of a close frame: 2-byte code + reason. Fails ("invalid") for a code that may not be sent, a reason
// longer than 123 bytes, or a reason that is not UTF-8.
[[nodiscard]] Result<std::string> close_payload(std::uint16_t code, std::string_view reason);

// A fresh random masking key (arc4random on macOS, the crypto library CSPRNG elsewhere).
[[nodiscard]] MaskKey random_mask() noexcept;

// Views text bytes as std::byte (no copy).
[[nodiscard]] std::span<const std::byte> as_bytes(std::string_view text) noexcept;

}   // namespace astrala::ws
