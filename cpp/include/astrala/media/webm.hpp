// WebM/Matroska reading (tracks, frame count, first frame) and the WebP poster made from the first VP8 key frame.
// Python reference: astrala/videogen.py (_vint, webm_info, vp8_to_webp, poster_from_webm). Byte shuffling only,
// no codec. Bounded: element sizes checked against their parent, nesting depth and element count limited.
#pragma once

#include <astrala/base/result.hpp>
#include <astrala/media/sniff.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace astrala::media {

inline constexpr std::size_t kWebmMaxDepth = 16;            // nested master elements
inline constexpr std::size_t kWebmMaxElements = 2'000'000;  // elements visited in one file
inline constexpr std::size_t kWebmMaxTracks = 64;

struct WebmTrack {
    std::optional<std::uint64_t> number, type, width, height;   // integers wider than 8 bytes saturate
    std::optional<std::string> codec;                            // CodecID, non-ASCII bytes as U+FFFD
};

struct WebmInfo {
    std::optional<std::string> codec;               // the video track's CodecID ("V_VP8")
    std::optional<std::uint64_t> width, height;
    std::uint64_t frames = 0;                       // blocks of the video track (all blocks when no video track)
    std::optional<Bytes> first_frame;               // view into the input: the first such block's frame data
    std::optional<std::string> audio;               // the audio track's CodecID if any
    std::uint64_t audio_blocks = 0;
    std::optional<double> seconds;                  // Duration * TimecodeScale / 1e9, rounded to 3 decimals
    std::vector<WebmTrack> tracks;
};

// videogen.webm_info: same fields for the same bytes. "parse" (400) for not-EBML, a truncated variable-size
// integer, or a Duration that is not 4 or 8 bytes (where Python raises); "limit" (413) past the depth/count limits.
[[nodiscard]] Result<WebmInfo> webm_info(Bytes data);

// videogen.vp8_to_webp: RIFF/WEBP with one "VP8 " chunk (odd lengths padded). "limit" if it cannot fit 32 bits.
[[nodiscard]] Result<std::vector<std::uint8_t>> vp8_to_webp(Bytes frame);

// videogen.poster_from_webm: the first frame as a WebP when the video codec is V_VP8 and the frame is a key frame
// (start code 9d 01 2a at offset 3); nullopt otherwise or when the file cannot be read.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> poster_from_webm(Bytes data);

}   // namespace astrala::media
