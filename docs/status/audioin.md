# audioin: audio as input to a chat

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

## What works (and how it was checked)

- **Composer**: attach audio files (file picker, drag and drop, paste) and record a voice message with the
  microphone (MediaRecorder; a red "Recording 0:12 / 3:00" bar with Stop-and-attach and Cancel; it stops by itself at
  3 minutes). Each clip is uploaded at once, shown as a chip with a small player, and removable (removing deletes it
  on the server). In the conversation each clip is a player plus a label: **Heard by the model** or **The model read
  a transcript, not the sound**, and a collapsible transcript.
- **Formats** (content-sniffed; the extension and the browser's type are ignored): WAV, MP3, FLAC decode in-process
  (miniaudio via mlx-audio); M4A/AAC, AIFF, CAF through macOS `afconvert`. No ffmpeg. WebM/Opus and OGG files are
  converted to WAV **in the browser** (Web Audio) before upload; the server refuses WebM (415). OGG/Vorbis is
  accepted by the server's sniffer but its server-side decode was not tested (no encoder on this machine). Every clip
  is stored as 16 kHz mono 16-bit WAV.
- **Model routing** (per turn, `astrala/audioin.py` `native()`):
  - llama.cpp: the running server's `/props` `modalities.audio`; before the model is loaded, the projector's GGUF
    header (`clip.has_audio_encoder`). Audio is sent as an `input_audio` part (base64 WAV).
  - LM Studio / custom OpenAI endpoints: `input_audio` only if their model list reports an audio capability;
    otherwise transcript.
  - Ollama: transcript (its native `/api/chat`, which Astrala uses, has no audio field).
  - MLX: transcript. mlx-vlm 0.8.3 does accept `audio=` in `stream_generate` (Gemma 4, MiniCPM-o, ...), but
    `astrala/providers/mlx.py` does not pass audio through (see Requests).
  - Transcripts are wrapped in `<audio_transcript name=.. seconds=..>` with a line saying the model did not hear the
    recording. The client's own `transcript` field is ignored; only the server's stored transcript is used.
- **/v1/chat/completions**: `input_audio` parts (base64 WAV/MP3/FLAC/M4A, sniffed, same caps) go to a model that
  hears audio as audio, else as a transcript (counted like `/v1/audio/transcriptions`). Bad base64 400, not audio 415.
  **Published agents** take text only (as with images), so audio is not accepted there either.
- **Limits**: 25 MB upload, 5 minutes per clip, 4 clips per message, 512 MB stored audio per account; uploads go
  through the account's rate limit and daily quota in server mode, and each transcription is recorded as a usage row
  on the speech-to-text model, exactly like dictation. No audio bytes or transcripts are logged.
- **Ownership**: clips live under `media/<account>/` via `media.save_file`; every read, playback, delete and every
  use in a chat turn is looked up by `(id, user_id)`; another account's clip id gives 404 / "no longer available".
  Playback is served as `audio/wav` with `nosniff`, `Content-Disposition: inline` and a sandbox CSP.
- **Retention**: a clip lives while a saved chat of its owner mentions it. A sweep (every 15 minutes, at upload for
  that account, and in the daily maintenance) deletes a clip that no chat of its owner mentions: 5 minutes after it
  was last sent in a saved chat, or 24 h after upload if it was never sent (temporary chats, abandoned uploads). So
  deleting a chat (or the 28-day purge) removes its audio within about 20 minutes. "Delete my data" deletes the `audioin_clips` rows
  (they carry `user_id`, picked up by `dataops.delete_user_data`); `audioin_ledger` (no `user_id`) lets the next sweep
  delete the files. Media retention (`media.cleanup`) may delete a file earlier; the transcript is then still used.
- **Context**: llama.cpp counts audio in its own prompt tokens, so the meter and auto-compact see it. The turn emits
  `audio_input` with a conservative estimate of 25 tokens/s (measured on LFM3-Omni: ~14 tokens/s; 80 prompt tokens
  for a 4 s clip + a one-line question). Compaction always uses transcripts (no audio is sent to the summarizer).

### Real runs (`tests/integration/test_audioin_real.py`, run and passed)
- Clip: Pocket TTS (voice "alba") saying "Hello. My locker code is four hundred and seventy two. Please remember it."
  (4.0 s). Whisper tiny transcript: "Hello, my locker code is 472. Please remember it."
- LFM3-Omni 2B Q4_K_M + mmproj Q8_0 on llama.cpp, chat turn with only "What is the locker code number said in the
  audio? Answer with the digits only." as text: reply **"472"**, label "heard", 151 prompt tokens, about 1 s.
- Same clip to `ollama::fake-native` (stub): it received the transcript block and no audio part.
- `/v1/chat/completions` with an `input_audio` part to LFM3-Omni: **"472"**, usage 80 prompt tokens.
- Outputs: `.test-data/audioin-outputs/` (`spoken-question.wav`, `real-report.json`, UI screenshots).
- Before coding, llama.cpp was probed directly: `/props` reports `{"vision": true, "video": true, "audio": true}` for
  this projector and answers "472" to an `input_audio` part (`probe-llama.log`).

## Tests
- `tests/unit/test_audioin.py` (13 tests): sniffing, 16 kHz mono normalization, caps, M4A/FLAC via afconvert, owner-only
  storage, account cap, sweep after chat delete and after "delete my data", transcript vs audio routing through
  `Agent.run`, another account's clip, compaction uses transcripts, `input_audio` part shape and path confinement,
  capability detection.
- `tests/integration/test_audioin_server.py` (4, server mode + stubs): feature loaded, roles (anon / no CSRF refused),
  upload sniff/caps (415, 413), transcription usage row, playback per account (user B and admin 404), chat turn and
  `/v1` with audio for models that cannot hear (stub sees the transcript, no audio part).
- `tests/integration/test_audioin_real.py` (1, `real_model`): above.
- `tests/ui/test_ui_chat_audio.py` (3, Chrome): attach a generated WAV, send, player + "read a transcript" label +
  transcript + reply, audio URL serves `audio/wav`, at 1280 light and 390 dark, no console errors; the recorder with a
  fake MediaStream (Web Audio oscillator): record and attach, cancel, the length cap, send a voice message.
  The real microphone was not driven.

## Not done
- MLX models that take audio (mlx-vlm `audio=`) get transcripts; passing audio needs a change in `providers/mlx.py`.
- No second audio-capable chat model was downloaded or tested (0 GB downloaded).
- OGG/Vorbis server-side decode untested; MP3 decode relies on the existing media path (no MP3 encoder here to test).
- Editing a sent message keeps text only (the audio of the edited message is not carried into the edit).
- Deleting a chat removes its audio at the next sweep (about 20 min), not in the same request.

## Routes
| Route | Role |
| --- | --- |
| `GET /api/audioin/status[?model=]` | user |
| `POST /api/audioin/clips?name=` | user |
| `GET /api/audioin/clips/{id}`, `GET /api/audioin/clips/{id}/audio`, `DELETE /api/audioin/clips/{id}` | user (own clips only) |
| `/v1/chat/completions` `input_audio` parts | existing route (account / API key auth) |

## Lines for README and STATUS
- README: "Send audio into a chat: attach a recording or record a voice message. Models that hear audio (llama.cpp
  with an audio projector, e.g. LFM3-Omni) get the sound; every other model gets a clearly marked transcript."
- STATUS: "Audio input in chat and `/v1/chat/completions` (`input_audio`): tested for real with LFM3-Omni 2B on
  llama.cpp (answered a number spoken only in the audio) and the transcript path with Whisper tiny."

## Requests for the lead
1. `static/vendor/fonts/icons.txt` subset has no audio icons (`graphic_eq`, `hearing`, `subtitles`, `hourglass_top`
   used by `media.js` is missing too); `mic`, `radio_button_unchecked`, `stop`, `text_snippet`, `check_circle` are used.
2. Immediate deletion: in `server.py` `DELETE /api/chats/{chat_id}`, after a successful delete, call
   `audioin.sweep(db, user=<owner>, grace=0)` (wrapped in try) so the chat's audio goes in the same request.
3. `dataops.delete_user_data` leaves every file under `media/<account>/` (images, TTS, audio). Suggest deleting
   `media.media_root() / media._safe_user(user_id)` there.
4. MLX audio: in `providers/mlx.py`, pass `m["audio"]` paths as `audio=` to `mlx_vlm.stream_generate` and add an
   `{"type": "audio"}` content entry, then let `audioin.native()` return True for MLX models whose config has an
   `audio_config`.
5. Module name `audioin` is already in `features.MODULES`; nothing to register.
