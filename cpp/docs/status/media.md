# astrala_media — status

Images and audio through macOS system frameworks (ImageIO + CoreGraphics, AudioToolbox, CoreFoundation; C APIs
only, no Objective-C++, nothing in `cpp/src/platform/`), plus our own WAV, WebM/EBML, WebP-wrapping, GLB and
header parsers. Depends on `astrala/base/result.hpp` only (header-only; the library does not link `astrala_base`).

## Build and test results

| configuration | command dir | tests | result |
|---|---|---|---|
| default (RelWithDebInfo) | `cpp/build-media` | 40 | 40 passed, 0 failed checks, 0 warnings |
| ASan + UBSan | `cpp/build-media-asan` | 40 | 40 passed, 0 sanitizer reports |
| Release (shipped) | `cpp/build-media-rel` | 40 | 40 passed, 0 warnings |

- Mutation loop (fixed-seed xorshift64*; bit flips, byte inserts/deletes, interesting values, truncation, block
  copies): default 3000 iterations per sample -> 54,000 runs of our own parsers (probe_image on 11 image samples,
  read_wav on 4 WAVs, webm_info/poster on 2 WebMs, validate_glb) and 3,300 runs through ImageIO/AudioToolbox
  (6 image + 5 audio samples, 300 each). Also run once under ASan with `ASTRALA_MEDIA_MUTATIONS=12000`:
  216,000 own-parser runs + 13,200 framework runs, no sanitizer report, no crash. The count is set with
  `ASTRALA_MEDIA_MUTATIONS`.
- Framework crash capture: before each ImageIO/AudioToolbox call the mutated input is written to
  `.test-data/cpp-media/crashes/current-<sample>.bin` and removed after the loop; a file left there is a crashing
  input. No file was left (no crash in Apple's frameworks seen).
- Truncation at every byte offset: PNG, JPEG (baseline + progressive), WebP (lossy, lossless, animated), APNG,
  GIF (no crash), WAV (every 3rd offset), fake.webm, GLB; ImageIO decode at every 7th offset of 4 formats.
- Thread sanitizer: not run; the library has no shared mutable state except a `std::call_once` in
  `restrict_image_decoders_process_wide`.
- Timing: the whole default suite takes ~6 s.

## Public API (namespace `astrala::media`)

`sniff.hpp` — `using Bytes = std::span<const std::uint8_t>`; `enum class Kind {unknown, png, jpeg, webp, gif, heic,
avif, bmp, tiff, svg, html, pdf, wav, mp3, m4a, flac, ogg, webm, aiff, caf, glb}`; `kind_name`, `mime_type`,
`is_raster`, `is_audio_container`; `sniff(Bytes)` (full classification); exact ports `sniff_image_store`,
`sniff_image_media`, `sniff_audio_in`, `sniff_audio_any`, `sniff_icon`, `ocr_image_magic`, `ollama_image_mime`.

`image.hpp` — `ImageLimits{max_side, max_pixels, max_bytes, min_side}`; `ImageInfo{kind, width, height, frames,
has_alpha, bit_depth, channels, interlaced, orientation, display_width(), display_height()}`;
`probe_image(Bytes, limits)` (headers only, caps applied); `RgbaImage` (straight RGBA8 sRGB, `create(w,h)` with
checked size arithmetic, `row(y)` spans, stride = width*4); `decode_image(Bytes, limits, max_side)`;
`resize`, `thumbnail`, `crop`, `center_square`; `encode_png`, `encode_jpeg(q)`, `webp_encoding_available`,
`encode_webp(q)`; `image_data_url(Bytes)`; `restrict_image_decoders_process_wide()`.

`audio.hpp` — `AudioLimits{max_input_bytes, max_seconds}`; `Pcm{rate, channels, samples (interleaved float)}`;
`AudioInfo{container, codec, sample_rate, channels, frames, seconds}`; `probe_audio`, `decode_audio(Bytes, rate,
channels, limits)`, `read_wav`, `write_wav(Pcm, WavFormat{pcm16,pcm24,float32})`, `encode_m4a_aac(Pcm, bitrate)`,
`resample(Pcm, rate)` (AudioConverter, mastering quality), `to_mono`; signal: `levels` (audiogen.stats),
`rms_dbfs`, `peak_dbfs`, `clipped_fraction`, `trim_silence` -> `Range`, `normalize_peak`, `normalize_rms`,
`py_round`; pipelines: `audioin_normalize(Bytes, max_seconds)` -> `{wav, seconds}`, `prepare_reference(Bytes)` ->
`{wav, ReferenceStats}`.

`webm.hpp` — `WebmTrack`, `WebmInfo{codec, width, height, frames, first_frame (view), audio, audio_blocks, seconds,
tracks}`; `webm_info(Bytes)`, `vp8_to_webp(Bytes)`, `poster_from_webm(Bytes)`.

`glb.hpp` — `GlbInfo{version, length, json, bin}`; `glb_magic_ok(Bytes)` (threed.py's check), `validate_glb(Bytes,
max_bytes, max_json)`.

Executable `astrala-media-probe` (`cpp/src/media/probe_main.cpp`): `image-info | image-png [max_side] | audio-info |
audio-wav RATE CH | webm-poster`, input on stdin (<= 64 MiB), output on stdout, exit 0 ok / 2 refused / 64 usage;
sets RLIMIT_CPU 60 s and restricts ImageIO to PNG/JPEG/WebP/GIF process-wide. Tested end to end (spawned with an
argument vector).

## Limits and constants

| constant | value | origin |
|---|---|---|
| `kImageMaxSide` / `kImageMaxPixels` | 8192 / 16,000,000 | icons.MAX_SIDE / MAX_PIXELS |
| `kImageMaxBytes` | 20 MiB | store.MAX_IMAGE_BYTES, threed/videogen MAX_UPLOAD |
| `kImageMaxFrames` / `kImageMaxChunks` | 10,000 / 100,000 | new (probe walk bounds) |
| `RgbaImage::create` ceiling | 32768 per side | new |
| `kAudioMaxInputBytes` / `kAudioMaxSeconds` | 25 MiB / 300 s | audioin.MAX_UPLOAD_MB / MAX_SECONDS |
| `kAudioMaxRate` / `kAudioMaxChannels` / `kWavMaxChunks` | 384 kHz / 8 / 4096 | new |
| `kSttRate`, `kAudioInMinSeconds` | 16000, 0.1 s | media.STT_RATE, audioin.MIN_SECONDS |
| `kRefRate`, `kRefMaxUploadBytes`, `kRefMaxRawSeconds`, `kRefMin/MaxSeconds` | 24000, 15 MiB, 180 s, 5/60 s | audiogen |
| m4a output ceiling | 256 MiB | new |
| `kWebmMaxDepth` / `kWebmMaxElements` / `kWebmMaxTracks` | 16 / 2,000,000 / 64 | new |
| `kGlbMaxBytes` / `kGlbMaxJsonBytes` | 512 MiB / 64 MiB | new |
| probe child input / CPU | 64 MiB / 60 s | new |

## Python use -> C++ replacement -> differences

| Python use | C++ replacement | differences |
|---|---|---|
| `media.MEDIA_TYPES`, `save_file` ext check | `mime_type(Kind)`, `kind_name` | storage/paths are not this library's (server/storage library) |
| `media.sniff_image` (png/jpg/webp, raises 502) | `sniff_image_media` | returns nullopt instead of raising; caller maps to 502 |
| `store.sniff_image` / `save_data_url` / `file_to_data_url` | `sniff_image_store`, `image_data_url` | base64 *decoding* of incoming data URLs is not here (belongs in base) |
| `icons.sniff` | `sniff_icon` | identical on all fixtures; SVG sanitising stays with the icons port |
| `icons.raster_to_png` (PIL open with formats=[kind], caps, first frame, exif_transpose, RGBA, centre crop, LANCZOS, PNG without info) | `probe_image` (caps before decode) + `decode_image` + `center_square` + `resize` + `encode_png` | CoreGraphics high-quality interpolation instead of Lanczos (pixel values differ slightly); ImageIO PNG carries an sRGB tag |
| `threed.image_dims` + MIN/MAX_SIDE 16/4096 | `probe_image(data, {max_side 4096, min_side 16, ...})` | header-only, no PIL decode; refuses damaged headers that PIL might open |
| `threed` GLB check `files["glb"][:4] == b"glTF"` | `glb_magic_ok`; stricter `validate_glb` | validate_glb is additional (spec rules) |
| `imagegen.png_size` | `probe_image` | also validates the whole chunk list |
| imagegen output PNG metadata | not needed | the Python app stores prompts in the `imagegen_images` table, not in PNG text chunks; no PNG text writer was built |
| `extract.ocr_image` magic gate | `ocr_image_magic` | identical |
| `api_ollama._mime` | `ollama_image_mime` (on decoded head bytes) | base64 decoding left to caller |
| videogen first-frame / imagegen reference upload: `M.sniff_image` | `sniff_image_media` (+ `probe_image` caps if wanted) | none |
| `videogen._vint`, `webm_info` | `webm_info` | same fields; values wider than 8 bytes saturate (Python: big int); depth 16 / 2M elements / 64 tracks limits (Python: recursion error or unbounded); Duration of other than 4/8 bytes is an error as in Python |
| `videogen.vp8_to_webp`, `poster_from_webm` | same names | byte-for-byte equal on fake_sd_video clip and both `.test-data/video-outputs/*.webm` |
| `media.wav_bytes` | `write_wav(pcm, pcm16)` | byte-for-byte equal (tested on a hex vector incl. clipping/truncation) |
| `audiogen.read_wav` (16-bit only, channel mean) | `read_wav` + `to_mono` | also reads 8/24/32-bit PCM and float; strict chunk validation (Python `wave` is lenient) |
| `media.decode_audio` / `audiogen.decode_any` (miniaudio in-process, `afconvert -f WAVE -d LEI16@rate -c 1` child, temp files) | `decode_audio(data, rate, channels)` (own WAV + AudioConverter; ExtAudioFile on memory callbacks for the rest) | no temp files, no child; duration cap enforced while decoding; Ogg/Opus decodes (Python could not); resampler differs from miniaudio (levels equal within 0.1 dB in tests) |
| `audioin.sniff` | `sniff_audio_in` | identical on fixtures and the Python test vectors |
| `audiogen.sniff_audio` / `AUDIO_MAGIC` | `sniff_audio_any` | identical |
| `audioin.normalize` | `audioin_normalize` | same messages/statuses; an over-long file is refused during decoding with "The audio is longer than N s. The limit is N s." (Python decodes everything, then reports the exact length) |
| `audiogen.stats` | `levels` | double accumulation vs float32 numpy: equal after rounding on 16 signals, tolerance 0.1 dB stated |
| `audiogen.trim_silence` | `trim_silence` | same frames/threshold/padding; boundaries equal on the 16 signals (tolerance 2 frames allowed) |
| `prepare_reference` (clip test 0.995 / 0.5 %, quiet < -42 dBFS, peak to 0.89) | `prepare_reference`, `clipped_fraction`, `normalize_peak` | same messages; the six Python test cases pass |
| `audiogen.store_item` `afconvert -f m4af -d aac` twin | `encode_m4a_aac` | same encoder: AAC payload (mdat) 1936-1937 bytes vs afconvert 1936, duration equal; container is 34.7 KB vs 6.0 KB because AudioFile reserves a larger `free` atom when writing through callbacks |
| `media.split_sentences`, model choice, HTTP | not media-format work | not in this library |

## Findings the lead asked for

- **WebP writing**: `CGImageDestinationCopyTypeIdentifiers` on this macOS 27.2 does not list
  `org.webmproject.webp` -> ImageIO cannot write WebP (`encode_webp` returns 501). The app does not need it: the
  only WebP it writes is the video poster, which is made by wrapping the VP8 key frame (`poster_from_webm`), no
  encoder involved. Anything else that wants a re-encoded image should write PNG or JPEG.
- **ImageIO decoding restriction**: decoding runs only for PNG/JPEG/WebP/GIF sniffed by our code; the type hint is
  passed, then `CGImageSourceGetType` must equal it and ImageIO's pixel size must equal our probed size, else the
  input is refused. HEIC/AVIF/BMP/TIFF are recognised by `sniff` but not decoded. `CGImageSourceSetAllowableTypes`
  (process-wide, once) is offered as `restrict_image_decoders_process_wide()` and used by the probe child.
- **Metadata**: re-encoding draws pixels into a fresh buffer; no source properties are passed. A JPEG with GPS IFD
  and Make "LeakCam" re-encodes without them (tested). ImageIO's JPEG writer always adds a ~90-byte Exif APP1 with
  only ColorSpace and PixelX/YDimension (tested: no GPS tag 0x8825 in it).
- **Browser recordings**: the UI converts recordings to 16 kHz WAV in the browser (`static/js/audio-input.js`,
  `static/js/media.js` `toWav`) and falls back to the raw `audio/webm` / `mp4` blob only if that fails.
  AudioToolbox readable types here: `3gp2 3gpp AIFC AIFF BW64 MPG1 MPG2 MPG3 MooV NeXT Oggf RF64 Sd2f W64f WAVE
  ac-3 adts amrf caff ec-3 flac loas m4af m4bf mp4f`. WebM/Matroska (Chrome/Edge `audio/webm;codecs=opus`) cannot
  be decoded -> 415 as in Python. Ogg/Opus (Firefox) decodes (tested on a hand-built Ogg/Opus file); Ogg/Vorbis is
  listed by AudioToolbox but untested (no Vorbis encoder on this machine). MP4/AAC (Safari) decodes. Python's path:
  miniaudio (WAV/MP3/FLAC/Vorbis) then `afconvert`, WebM refused.
- **Hostile media runs in-process**: `probe_image`, `read_wav`, `webm_info`, `validate_glb` and the sniffers are
  our bounded code. `decode_image`, `probe_audio`/`decode_audio` for non-WAV containers, `encode_*` and
  `resample` call Apple's ImageIO/AudioToolbox **inside the calling process**; a bug there would crash or corrupt
  the server. The application can run decoding in the short-lived child `astrala-media-probe` (stdin/stdout,
  CPU limit, ImageIO type restriction) with a wall-clock timeout in the parent.

## Not implemented

- PNG text-chunk writer (not used by the Python app; see table).
- WebP encoding (system has no encoder; returns 501).
- Decoding of HEIC/AVIF/BMP/TIFF (recognised and refused by design).
- Thumbnails for the gallery are `decode_image(data, limits, max_side)` + `encode_*`; there is no gallery code here.

## Files

- `cpp/include/astrala/media/{sniff,image,audio,webm,glb}.hpp`
- `cpp/src/media/{CMakeLists.txt, detail.hpp, sniff.cpp, image_probe.cpp, image_codec.cpp, wav.cpp,
  audio_codec.cpp, signal.cpp, pipelines.cpp, webm.cpp, glb.cpp, probe_main.cpp}`
- `cpp/tests/media/{main.cpp, fixtures.hpp, sniff_test.cpp, image_test.cpp, audio_test.cpp, webm_glb_test.cpp,
  mutation_test.cpp, make_fixtures.py}`, `cpp/tests/media/fixtures/` (40 generated files + `expected.txt` with the
  Python answers; 760 KB). Regenerate: `ASTRALA_DATA=.test-data/cpp-media/data .venv/bin/python -I
  cpp/tests/media/make_fixtures.py` (imports astrala.* with a scratch data dir; uses PIL/numpy, afconvert, sips).
- Read-only inputs used by tests when present: `.test-data/audiogen-outputs/*.wav`,
  `.test-data/video-outputs/*.webm` (+ Python posters in `.test-data/cpp-media/expected/`), and the system MP3
  `/System/Library/PrivateFrameworks/PersonalAudio.framework/Versions/A/Resources/Enrollment_1.mp3` (not copied).

## Requests for the lead

- None outside `cpp/`. The test target links only `astrala_media`; `astrala/base/result.hpp` is used header-only.
- The base64 encoder inside `image_data_url` is local; when `base` gains base64, switch to it.
- `CMakeLists.txt` of this library adds the executable `astrala-media-probe` and test compile definitions
  (fixture path, repo root, probe path) — within this library's own file.

## Change by WP-10 (2026-12-09): `MAX_SECONDS` for the probe program

Made by the apicompat builder at the coordinator's request, as described in audio3d.md "Requests" item 0. Only `cpp/src/media/probe_main.cpp`, one new test file and the test list in `cpp/src/media/CMakeLists.txt` changed.
- **The argument.** `audio-info [MAX_SECONDS]` and `audio-wav RATE CH [MAX_SECONDS]` take an optional trailing duration cap.
  - It is parsed with `std::from_chars` into a double; the whole argument must parse.
  - It must be finite and in (0, 86400]. Anything else, or an extra argument, exits 64 (usage).
  - The cap is passed as `AudioLimits.max_seconds` to `probe_audio` / `decode_audio`, so it applies to the header and while samples arrive.
  - Without the argument the cap is `kAudioMaxSeconds` (300 s), as before. `kCpuSeconds` (60) is unchanged.
- **Tests (`cpp/tests/media/probe_args_test.cpp`, 3 tests):**
  - the default is unchanged: a 2 s clip, and a 301 s clip refused without a cap but probed and decoded with `400`;
  - the cap is enforced: 1.5 on a 2 s clip gives exit 2; 2.5 and 86400 pass;
  - bad values exit 64: 0, -1, 86400.5, 1e9, nan, inf, abc, 1.5x, empty, " 2", 0x10, and an extra argument.
- **Results:** test_media passes 43/43 in debug (build-wp10) and ASan+UBSan (build-wp10-asan).
- **Observation for the media owner, not changed.** `decode_audio` resampling 1 kHz to 8 kHz returns about 63 ms less than the input: 300.937 s for a 301 s clip. The end of the resampler looks unflushed.
