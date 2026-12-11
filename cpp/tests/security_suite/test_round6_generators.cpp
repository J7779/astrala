// Port of tests/security/test_round6_generators.py (slice X5): round 6 security fixes, area `generators` (image /
// video / 3D / audio generation, audio input, media).
//
// Every test of the Python file calls functions of the old Python app directly (audioin, audiogen, imagegen,
// videogen, media, dataops, gpu_jobs, FastAPI TestClient apps), none drives the server. They are kept here under the
// same names and skipped with the C++ unit test of the owning package that covers the same behaviour; where none
// exists yet the skip says so and cpp/docs/status/conformance_x5.md lists it as a request to that package.
#include "kit/kit.hpp"

using namespace astrala::kit;

namespace {

#define COVERED_BY(name, where) \
    TEST(name) { skip("unit test of the Python app; C++ coverage: " where); }

// G1: decoding is capped
COVERED_BY(test_g1_audioin_normalize_refuses_without_decoding_everything,
           "cpp/tests/media/audio_test.cpp audio_audioin_normalize_python_cases, audio_duration_caps; "
           "cpp/tests/feat_audio3d/probe_test.cpp probe_cap_just_under_and_just_over")
COVERED_BY(test_g1_voice_reference_refuses_without_decoding_everything,
           "cpp/tests/media/audio_test.cpp audio_prepare_reference_python_cases, audio_duration_caps")
COVERED_BY(test_g1_transcription_is_capped,
           "cpp/tests/feat_apicompat/routes_test.cpp transcription_is_capped_charged_and_formatted, long_clips_are_decoded_only_in_the_child")
COVERED_BY(test_g1_memory_and_time_stay_bounded,
           "cpp/tests/feat_audio3d/probe_test.cpp two_hour_silent_clip_does_not_grow_server_memory")
COVERED_BY(test_g1_chat_audio_parts_are_limited_per_request,
           "cpp/tests/feat_apicompat/routes_test.cpp v1_input_audio_limits_and_transcripts")
// G2: no <lora:...> from user text reaches sd-cli
COVERED_BY(test_g2_image_prompt_with_lora_tag_is_refused_and_stripped,
           "cpp/tests/feat_imagegen/security_test.cpp g2_lora_tags_are_refused_in_requests_and_stripped_from_argv")
COVERED_BY(test_g2_video_prompt_with_lora_tag_is_refused_and_stripped,
           "cpp/tests/feat_imagegen/security_test.cpp g2_lora_tags_are_refused_in_requests_and_stripped_from_argv (parse_video_request)")
// G3 / G5: "delete my data"
COVERED_BY(test_g3_delete_my_data_removes_voice_recordings,
           "cpp/tests/feat_dataops/media_delete_test.cpp delete_my_data_removes_audio_voices_clips_models_and_chats")
COVERED_BY(test_g5_delete_my_data_keeps_video_and_3d_quota_ledgers,
           "cpp/tests/feat_imagegen/security_test.cpp g5_daily_quota_survives_deleting_images (video ledger; the 3D "
           "ledger after delete_user_data is requested from feat_dataops / feat_audio3d)")
// G6 / S3: video bundles pinned by revision
COVERED_BY(test_g6_video_setup_passes_the_pinned_revision,
           "none yet (requested from feat_imagegen: POST /api/videogen/setup passes each bundle file's pinned revision)")
// G8: input pictures have a pixel limit
COVERED_BY(test_g8_huge_input_pictures_are_refused,
           "cpp/tests/feat_imagegen/security_test.cpp g8_input_pictures_are_capped_from_the_header")
// G7 / X1: voice enrolment limits
COVERED_BY(test_g7_voice_enrolment_is_rate_limited_and_capped_before_decoding,
           "cpp/tests/feat_audio3d/routes_test.cpp voice_enrolment_order_round6_g7")
// G9: voice / language names
COVERED_BY(test_g9_voice_and_language_names_are_validated,
           "cpp/tests/feat_audio3d/unit_test.cpp audio_names_are_checked_round6_g9")
// G4: time limit per job, admin cancel
COVERED_BY(test_g4_a_job_past_its_time_limit_is_stopped,
           "cpp/tests/feat_audio3d/helper_test.cpp legacy_worker_runs_and_time_limit_kills_round6_g4; "
           "cpp/tests/feat_imagegen/security_test.cpp g4_cancel_and_time_limit_stop_the_process_group")
COVERED_BY(test_g4_job_limits_have_generous_defaults,
           "cpp/tests/feat_imagegen/fixtures_test.cpp fixture_engine_failure_and_timeout_texts_match_python (limits "
           "1800/7200); cpp/tests/feat_audio3d/settings_test.cpp (job_limit); video >= 5940 s requested from feat_imagegen")
COVERED_BY(test_g4_admin_lists_and_cancels_any_accounts_job,
           "cpp/tests/feat_imagegen/security_test.cpp g4_admin_lists_and_cancels_every_account_job")
// G11: engine error lines stay with admins
COVERED_BY(test_g11_engine_error_line_is_not_shown_to_the_account,
           "cpp/tests/feat_imagegen/security_test.cpp g11_engine_lines_reach_admins_only; "
           "cpp/tests/feat_imagegen/fixtures_test.cpp fixture_engine_failure_and_timeout_texts_match_python")
COVERED_BY(test_g11_audio_worker_message_is_admin_only,
           "cpp/tests/feat_audio3d/routes_test.cpp engine_errors_are_admin_only_round6_g11")
// G10: workers do not outlive a killed server
COVERED_BY(test_g10_python_worker_exits_when_its_server_is_killed,
           "cpp/tests/proc/guardian_test.cpp guardian_kills_the_grandchild_when_the_parent_is_sigkilled, "
           "parent_watch_fires_when_the_process_exits")
COVERED_BY(test_g10_next_start_stops_strays_it_recorded_and_nothing_else,
           "partly cpp/tests/feat_localmodels/llama_test.cpp llama_stray_sweep (llama.cpp only); generation-engine "
           "strays (recorded pid files, reused pid left alone) requested from media / feat_imagegen")
COVERED_BY(test_g10_engines_record_their_children,
           "a source inspection of the Python engines; in C++ every engine child runs under proc's guardian: "
           "cpp/tests/feat_imagegen/security_test.cpp g4_cancel_and_time_limit_stop_the_process_group, "
           "cpp/tests/feat_audio3d/legacy3d_test.cpp legacy_threed_worker_sandboxed_and_group_killed")
// X2: image jobs queue fairly on the GPU lock
COVERED_BY(test_x2_image_jobs_wait_in_the_shared_fifo_and_can_be_cancelled_while_waiting,
           "cpp/tests/feat_audio3d/routes_test.cpp one_heavy_job_at_a_time_fifo_and_cancel (FIFO across image and "
           "audio kinds requested from feat_imagegen)")
// X4 / X7 / speech side effects: usage accounting
COVERED_BY(test_x7_speech_to_text_is_charged_by_audio_seconds,
           "cpp/tests/feat_apicompat/routes_test.cpp transcription_is_capped_charged_and_formatted")
COVERED_BY(test_speech_v1_is_charged_once_to_the_key_and_not_kept,
           "cpp/tests/feat_audio3d/routes_test.cpp speak_result_is_not_kept")
COVERED_BY(test_x4_image_jobs_are_charged_to_the_callers_principal,
           "cpp/tests/feat_imagegen/security_test.cpp x8_storage_cap_and_x4_usage_charged_to_the_caller")
// X8: per-account storage cap
COVERED_BY(test_x8_storage_cap_refuses_new_jobs,
           "cpp/tests/feat_audio3d/routes_test.cpp storage_cap_round6_x8_and_quota; "
           "cpp/tests/feat_imagegen/security_test.cpp x8_storage_cap_and_x4_usage_charged_to_the_caller")
// S2: speech models load offline
COVERED_BY(test_s2_speech_model_load_makes_no_hub_request,
           "models load only in sandboxed helpers without network: cpp/tests/feat_helpers/host_test.cpp "
           "host_sandbox_refuses_writes_outside_and_network (an engine-side test that a config naming a hub "
           "tokenizer opens no connection is requested from the speech engine package s1)")

#undef COVERED_BY

}   // namespace

KIT_MAIN
