// Framing tests: RFC 6455 section 5.7 examples and an Autobahn-style case list (written for this library), hostile
// input (truncation at every offset, bad lengths, limits) and a deterministic mutation loop.
#include <cstdint>
#include <string>
#include <vector>

#include "astrala/ws/frame.hpp"
#include "test.hpp"
#include "test_streams.hpp"

using namespace astrala;
using namespace astrala::ws;
using namespace astrala::ws::testing;

namespace {

struct Decoded {
    std::vector<Event> events;
    std::optional<Error> error;
    std::size_t consumed = 0;   // bytes consumed before the error / end
};

// Feeds `in` in chunks of `chunk` bytes (0 = all at once).
Decoded decode(Role role, std::span<const std::byte> in, std::size_t chunk = 0, Limits limits = {}) {
    Decoder d(role, limits);
    Decoded out;
    std::size_t pos = 0;
    while (pos < in.size()) {
        const std::size_t n = chunk == 0 ? in.size() - pos : std::min(chunk, in.size() - pos);
        auto piece = in.subspan(pos, n);
        while (!piece.empty()) {
            auto step = d.advance(piece);
            if (!step) {
                out.error = step.error();
                out.consumed = pos;
                return out;
            }
            piece = piece.subspan(step->consumed);
            pos += step->consumed;
            if (step->event) out.events.push_back(std::move(*step->event));
            else if (!piece.empty()) {
                out.error = Error{"test", "decoder stopped early", 0};
                return out;
            }
        }
    }
    out.consumed = pos;
    return out;
}

std::string err(const Decoded& d) { return d.error ? d.error->code : std::string("none"); }

}   // namespace

TEST(rfc6455_single_frame_unmasked_text) {
    const auto in = bytes({0x81, 0x05, 0x48, 0x65, 0x6c, 0x6c, 0x6f});
    auto d = decode(Role::client, in);
    REQUIRE(!d.error && d.events.size() == 1);
    CHECK(d.events[0].kind == Event::Kind::text);
    CHECK_EQ(d.events[0].data, std::string("Hello"));
    auto enc = encode_frame(Opcode::text, true, as_bytes("Hello"), std::nullopt);
    REQUIRE(enc.has_value());
    CHECK(*enc == in);
}

TEST(rfc6455_single_frame_masked_text) {
    const auto in = bytes({0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58});
    auto d = decode(Role::server, in);
    REQUIRE(!d.error && d.events.size() == 1);
    CHECK_EQ(d.events[0].data, std::string("Hello"));
    const MaskKey key{std::byte{0x37}, std::byte{0xfa}, std::byte{0x21}, std::byte{0x3d}};
    auto enc = encode_frame(Opcode::text, true, as_bytes("Hello"), key);
    REQUIRE(enc.has_value());
    CHECK(*enc == in);
}

TEST(rfc6455_fragmented_unmasked_text) {
    auto in = bytes({0x01, 0x03, 0x48, 0x65, 0x6c});
    append(in, bytes({0x80, 0x02, 0x6c, 0x6f}));
    for (std::size_t chunk : {0u, 1u, 2u, 3u}) {
        auto d = decode(Role::client, in, chunk);
        REQUIRE(!d.error && d.events.size() == 1);
        CHECK_EQ(d.events[0].data, std::string("Hello"));
    }
}

TEST(rfc6455_ping_and_masked_pong) {
    auto d = decode(Role::client, bytes({0x89, 0x05, 0x48, 0x65, 0x6c, 0x6c, 0x6f}));
    REQUIRE(!d.error && d.events.size() == 1);
    CHECK(d.events[0].kind == Event::Kind::ping);
    CHECK_EQ(d.events[0].data, std::string("Hello"));
    auto p = decode(Role::server, bytes({0x8a, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58}));
    REQUIRE(!p.error && p.events.size() == 1);
    CHECK(p.events[0].kind == Event::Kind::pong);
    CHECK_EQ(p.events[0].data, std::string("Hello"));
}

TEST(rfc6455_256_bytes_and_64k_binary) {
    const std::string a(256, 'a');
    auto e1 = encode_frame(Opcode::binary, true, as_bytes(a), std::nullopt);
    REQUIRE(e1.has_value());
    CHECK((std::vector<std::byte>(e1->begin(), e1->begin() + 4) == bytes({0x82, 0x7E, 0x01, 0x00})));
    const std::string b(65536, 'b');
    auto e2 = encode_frame(Opcode::binary, true, as_bytes(b), std::nullopt);
    REQUIRE(e2.has_value());
    CHECK((std::vector<std::byte>(e2->begin(), e2->begin() + 10) == bytes({0x82, 0x7F, 0, 0, 0, 0, 0, 1, 0, 0})));
    auto d = decode(Role::client, *e2);
    REQUIRE(!d.error && d.events.size() == 1);
    CHECK(d.events[0].kind == Event::Kind::binary);
    CHECK_EQ(d.events[0].data.size(), std::size_t{65536});
}

TEST(length_boundaries_roundtrip_both_roles) {
    for (std::size_t n : {0u, 1u, 124u, 125u, 126u, 127u, 65535u, 65536u, 65537u, 200000u}) {
        std::string payload(n, '\0');
        for (std::size_t i = 0; i < n; ++i) payload[i] = static_cast<char>(i * 7);
        const std::size_t header = n <= 125 ? 2 : (n <= 65535 ? 4 : 10);
        auto s = encode_frame(Opcode::binary, true, as_bytes(payload), std::nullopt);
        REQUIRE(s.has_value());
        CHECK_EQ(s->size(), header + n);
        auto c = encode_frame(Opcode::binary, true, as_bytes(payload), random_mask());
        REQUIRE(c.has_value());
        CHECK_EQ(c->size(), header + 4 + n);
        auto ds = decode(Role::client, *s, 1000);
        auto dc = decode(Role::server, *c, 7);
        REQUIRE(!ds.error && !dc.error && ds.events.size() == 1 && dc.events.size() == 1);
        CHECK(ds.events[0].data == payload);
        CHECK(dc.events[0].data == payload);
    }
}

TEST(fragmented_text_with_utf8_split_across_frames) {
    const std::string text = "\xce\xba\xe1\xbd\xb9\xcf\x83\xce\xbc\xce\xb5 \xf0\x9d\x84\x9e";   // "κόσμε 𝄞"
    for (std::size_t cut1 = 1; cut1 < text.size(); ++cut1) {
        const std::size_t cut2 = std::min(text.size() - 1, cut1 + 2);
        std::vector<std::byte> in = raw_frame(0x01, text.substr(0, cut1), true);
        if (cut2 > cut1) {
            append(in, raw_frame(0x00, text.substr(cut1, cut2 - cut1), true));
            append(in, raw_frame(0x80, text.substr(cut2), true));
        } else {
            append(in, raw_frame(0x80, text.substr(cut1), true));
        }
        auto d = decode(Role::server, in, 3);
        REQUIRE(!d.error && d.events.size() == 1);
        CHECK(d.events[0].data == text);
    }
}

TEST(invalid_utf8_at_every_position_fails_fast) {
    const std::string text = "Hello-\xce\xba\xe1\xbd\xb9\xcf\x83\xce\xbc\xce\xb5-\xe2\x82\xac-\xf0\x9d\x84\x9e!";
    for (std::size_t i = 0; i < text.size(); ++i) {
        std::string bad = text;
        bad[i] = '\xff';
        const auto in = raw_frame(0x81, bad, false);
        auto d = decode(Role::client, in, 1);
        REQUIRE(d.error.has_value());
        CHECK_EQ(d.error->code, std::string("invalid_utf8"));
        CHECK_EQ(d.consumed, 2 + i);   // failed on the bad byte itself, not at the end of the frame
        // the same split over two fragments
        auto in2 = raw_frame(0x01, bad.substr(0, i), false);
        append(in2, raw_frame(0x80, bad.substr(i), false));
        CHECK_EQ(err(decode(Role::client, in2)), std::string("invalid_utf8"));
    }
}

TEST(utf8_validator_vectors) {
    CHECK(valid_utf8(""));
    CHECK(valid_utf8("ascii"));
    CHECK(valid_utf8("\xed\x9f\xbf"));          // U+D7FF
    CHECK(valid_utf8("\xee\x80\x80"));          // U+E000
    CHECK(valid_utf8("\xf4\x8f\xbf\xbf"));      // U+10FFFF
    CHECK(valid_utf8(std::string_view("\0", 1)));
    for (std::string_view bad : {"\x80", "\xbf", "\xc0\x80", "\xc1\xbf", "\xe0\x80\x80", "\xe0\x9f\xbf", "\xed\xa0\x80",
                                 "\xed\xbf\xbf", "\xf0\x80\x80\x80", "\xf0\x8f\xbf\xbf", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80",
                                 "\xf8\x88\x80\x80\x80", "\xfe", "\xff", "\xc2", "\xe2\x82", "\xf0\x9d\x84", "\xc2\x41"})
        CHECK(!valid_utf8(bad));
    Utf8Validator v;
    CHECK(v.feed(as_bytes("\xf0\x9d")));
    CHECK(!v.complete());
    CHECK(v.feed(as_bytes("\x84\x9e")));
    CHECK(v.complete());
}

TEST(control_frame_between_fragments) {
    auto in = raw_frame(0x01, "Hel", true);
    append(in, raw_frame(0x89, "p1", true));
    append(in, raw_frame(0x00, "l", true));
    append(in, raw_frame(0x8A, "", true));
    append(in, raw_frame(0x80, "o", true));
    auto d = decode(Role::server, in, 2);
    REQUIRE(!d.error && d.events.size() == 3);
    CHECK(d.events[0].kind == Event::Kind::ping);
    CHECK(d.events[1].kind == Event::Kind::pong);
    CHECK(d.events[2].kind == Event::Kind::text);
    CHECK_EQ(d.events[2].data, std::string("Hello"));
}

TEST(oversize_and_fragmented_control_frames) {
    CHECK_EQ(err(decode(Role::server, raw_frame(0x89, std::string(126, 'x'), true))), std::string("protocol"));
    CHECK_EQ(err(decode(Role::server, raw_frame(0x88, std::string(126, 'x'), true))), std::string("protocol"));
    CHECK_EQ(err(decode(Role::server, raw_frame(0x09, "x", true))), std::string("protocol"));   // fin=0 ping
    CHECK_EQ(err(decode(Role::server, raw_frame(0x89, std::string(125, 'x'), true))), std::string("none"));
    CHECK(!encode_frame(Opcode::ping, true, as_bytes(std::string(126, 'x')), std::nullopt).has_value());
    CHECK(!encode_frame(Opcode::close, false, {}, std::nullopt).has_value());
}

TEST(masking_rules_per_role) {
    auto d = decode(Role::server, raw_frame(0x81, "hi", false));
    CHECK_EQ(err(d), std::string("protocol"));
    CHECK_EQ(close_code_for(*d.error), kCloseProtocolError);
    CHECK_EQ(err(decode(Role::client, raw_frame(0x81, "hi", true))), std::string("protocol"));
}

TEST(reserved_bits_and_unknown_opcodes) {
    for (std::uint8_t rsv : std::array<std::uint8_t, 4>{0x40, 0x20, 0x10, 0x70}) {
        CHECK_EQ(err(decode(Role::server, raw_frame(static_cast<std::uint8_t>(0x81 | rsv), "x", true))), std::string("protocol"));
        CHECK_EQ(err(decode(Role::server, raw_frame(static_cast<std::uint8_t>(0x89 | rsv), "", true))), std::string("protocol"));
    }
    for (std::uint8_t op : std::array<std::uint8_t, 10>{3, 4, 5, 6, 7, 0xB, 0xC, 0xD, 0xE, 0xF})
        CHECK_EQ(err(decode(Role::server, raw_frame(static_cast<std::uint8_t>(0x80 | op), "", true))), std::string("protocol"));
    // the error comes from the first byte alone
    Decoder dec(Role::server);
    CHECK(!dec.advance(bytes({0x83})).has_value());
}

TEST(fragmentation_sequence_errors) {
    CHECK_EQ(err(decode(Role::server, raw_frame(0x80, "x", true))), std::string("protocol"));   // continuation first
    auto in = raw_frame(0x01, "a", true);
    append(in, raw_frame(0x81, "b", true));   // new text inside a message
    CHECK_EQ(err(decode(Role::server, in)), std::string("protocol"));
    auto in2 = raw_frame(0x02, "a", true);
    append(in2, raw_frame(0x02, "b", true));
    CHECK_EQ(err(decode(Role::server, in2)), std::string("protocol"));
}

TEST(close_codes_and_reasons) {
    auto close_with = [](std::uint16_t code, std::string_view reason) {
        std::string p;
        p.push_back(static_cast<char>(code >> 8));
        p.push_back(static_cast<char>(code & 0xFF));
        p.append(reason);
        return decode(Role::server, raw_frame(0x88, p, true));
    };
    for (std::uint16_t bad : std::vector<std::uint16_t>{0, 1, 999, 1004, 1005, 1006, 1015, 1016, 1100, 2000, 2999, 5000, 65535})
        CHECK_EQ(err(close_with(bad, "")), std::string("protocol"));
    for (std::uint16_t good : std::vector<std::uint16_t>{1000, 1001, 1002, 1003, 1007, 1008, 1009, 1010, 1011, 1012, 1013, 1014, 3000, 3999, 4000, 4999}) {
        auto d = close_with(good, "bye");
        REQUIRE(!d.error && d.events.size() == 1);
        CHECK_EQ(d.events[0].close_code, good);
        CHECK_EQ(d.events[0].data, std::string("bye"));
    }
    auto bad_reason = close_with(1000, "\xce\xba\xff");
    CHECK_EQ(err(bad_reason), std::string("invalid_utf8"));
    CHECK_EQ(close_code_for(*bad_reason.error), kCloseInvalidPayload);
    auto empty = decode(Role::server, raw_frame(0x88, "", true));
    REQUIRE(!empty.error && empty.events.size() == 1);
    CHECK_EQ(empty.events[0].close_code, kCloseNoStatus);
    CHECK_EQ(err(decode(Role::server, raw_frame(0x88, "x", true))), std::string("protocol"));
    // the encoder side
    CHECK(close_payload(1000, "ok").has_value());
    CHECK(!close_payload(1005, "").has_value());
    CHECK(!close_payload(1006, "").has_value());
    CHECK(!close_payload(999, "").has_value());
    CHECK(!close_payload(1000, std::string(124, 'x')).has_value());
    CHECK(close_payload(1000, std::string(123, 'x')).has_value());
    CHECK(!close_payload(1000, "\xff").has_value());
}

TEST(truncated_frames_at_every_offset) {
    std::vector<std::vector<std::byte>> samples;
    samples.push_back(raw_frame(0x81, "Hello", true));
    samples.push_back(raw_frame(0x82, std::string(300, 'z'), true));
    samples.push_back(raw_frame(0x82, std::string(70000, 'y'), true));
    samples.push_back(raw_frame(0x88, "\x03\xe8" "bye", true));
    for (const auto& s : samples) {
        for (std::size_t k = 0; k < s.size(); k += (s.size() > 1000 ? 97 : 1)) {
            auto d = decode(Role::server, std::span(s).first(k), 1);
            CHECK(!d.error);
            CHECK(d.events.empty());
            CHECK_EQ(d.consumed, k);
        }
        auto full = decode(Role::server, s);
        CHECK(!full.error && full.events.size() == 1);
    }
}

TEST(length_field_hostile_values) {
    // 64-bit length with the top bit set
    auto top = bytes({0x82, 0xFF, 0x80, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4});
    CHECK_EQ(err(decode(Role::server, top)), std::string("protocol"));
    // non-minimal encodings
    CHECK_EQ(err(decode(Role::server, bytes({0x82, 0xFE, 0x00, 0x05, 1, 2, 3, 4}))), std::string("protocol"));
    CHECK_EQ(err(decode(Role::server, bytes({0x82, 0xFF, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 1, 2, 3, 4}))), std::string("protocol"));
    // huge but valid length: refused by the limit from the header alone (no payload, nothing allocated)
    auto huge = bytes({0x82, 0xFF, 0x40, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4});
    auto d = decode(Role::server, huge);
    CHECK_EQ(err(d), std::string("limit"));
    CHECK_EQ(close_code_for(*d.error), kCloseTooBig);
}

TEST(frame_and_message_limits) {
    Limits lim{.max_frame_payload = 100, .max_message = 250};
    CHECK_EQ(err(decode(Role::server, raw_frame(0x82, std::string(100, 'a'), true), 0, lim)), std::string("none"));
    // only the header of the oversize frame is given: refused before any payload
    auto big = raw_frame(0x82, std::string(101, 'a'), true);
    CHECK_EQ(err(decode(Role::server, std::span(big).first(6), 0, lim)), std::string("limit"));
    auto msg = raw_frame(0x02, std::string(100, 'a'), true);
    append(msg, raw_frame(0x00, std::string(100, 'a'), true));
    append(msg, raw_frame(0x80, std::string(51, 'a'), true));
    CHECK_EQ(err(decode(Role::server, msg, 0, lim)), std::string("limit"));
    auto ok = raw_frame(0x02, std::string(100, 'a'), true);
    append(ok, raw_frame(0x00, std::string(100, 'a'), true));
    append(ok, raw_frame(0x80, std::string(50, 'a'), true));
    auto d = decode(Role::server, ok, 0, lim);
    REQUIRE(!d.error && d.events.size() == 1);
    CHECK_EQ(d.events[0].data.size(), std::size_t{250});
}

TEST(errors_are_sticky) {
    Decoder d(Role::server);
    CHECK(!d.advance(bytes({0x81, 0x05})).has_value());
    CHECK(!d.advance(raw_frame(0x81, "x", true)).has_value());
}

TEST(mutation_loop_never_crashes) {
    std::vector<std::vector<std::byte>> samples;
    {
        auto s = raw_frame(0x01, "Hel\xce", true);
        append(s, raw_frame(0x89, "ping", true));
        append(s, raw_frame(0x80, "\xbalo", true));
        append(s, raw_frame(0x88, "\x03\xe8" "done", true));
        samples.push_back(s);
        samples.push_back(raw_frame(0x82, std::string(300, 'q'), true));
        samples.push_back(raw_frame(0x82, std::string(66000, 'r'), true));
        samples.push_back(raw_frame(0x8A, "", true));
    }
    std::uint64_t state = 0x9E3779B97F4A7C15ull;
    auto next = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    constexpr int kIterations = 5000;
    std::size_t events = 0;
    std::size_t errors = 0;
    for (int it = 0; it < kIterations; ++it) {
        auto s = samples[next() % samples.size()];
        const int edits = 1 + static_cast<int>(next() % 4);
        for (int e = 0; e < edits; ++e) {
            if (s.empty()) break;
            const std::size_t at = next() % s.size();
            switch (next() % 4) {
                case 0: s[at] ^= std::byte{static_cast<std::uint8_t>(1u << (next() % 8))}; break;
                case 1: s.insert(s.begin() + static_cast<std::ptrdiff_t>(at), std::byte{static_cast<std::uint8_t>(next())}); break;
                case 2: s.erase(s.begin() + static_cast<std::ptrdiff_t>(at)); break;
                default: s[at] = std::byte{static_cast<std::uint8_t>(next())}; break;
            }
        }
        const Role role = (next() & 1) ? Role::server : Role::client;
        auto d = decode(role, s, 1 + next() % 64, Limits{.max_frame_payload = 1u << 20, .max_message = 1u << 20});
        if (d.error) ++errors;
        for (const auto& ev : d.events) {
            ++events;
            if (ev.kind == Event::Kind::text) CHECK(valid_utf8(ev.data));
            if (ev.kind == Event::Kind::ping || ev.kind == Event::Kind::pong) CHECK(ev.data.size() <= kMaxControlPayload);
        }
    }
    CHECK(errors > 0);
    CHECK(events > 0);
}
