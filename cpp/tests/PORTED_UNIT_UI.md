# tests/unit and tests/ui → C++ (builder "tests-unit", 2026-12-10)

One row per Python test function. Status words:

- **ported** — a C++ test written for this mapping repeats the Python assertions (file named in the row).
- **verified** — the cited C++ test was compared with the Python test assertion by assertion and makes every one
  (differences that are only Python typing or object protocol are named in the row).
- **FAILING** — a ported assertion fails because the C++ library behaves differently; the row says how. Kept failing.
- **NOT RUN** (inside a row) — compiled but not run by this builder, because its harness starts a Python helper.
- **already covered by** — a C++ test of that library carries the same test name (suffix match on the TEST name;
  the library builders ported their Python cases when they wrote the library, CPP_COMMON.md).
- **not verified per assertion** — not compared yet. These rows are the remaining work before tests/ can be deleted.
- **not ported** (UI) — no browser port yet.
- **dropped: reason** — MLX, 3-D, voice cloning / TTS, or Python-only internals (.scratch/NOPY.md).

New C++ files:

| File | Ports | Registered in |
|---|---|---|
| cpp/tests/app/config_ported_test.cpp | tests/unit/test_config.py (17 TESTs) | glob in cpp/src/app/CMakeLists.txt (no edit) |
| cpp/tests/app/security_ported_test.cpp | tests/unit/test_security_headers.py (13 TESTs) | glob (no edit) |
| cpp/tests/app/policy_ported_test.cpp | tests/unit/test_access_policy.py, test_auth_routes.py test_principal_roles (6 TESTs) | glob (no edit) |
| cpp/tests/feat_agent/topics_ported_test.cpp | tests/unit/test_topics.py (3 TESTs) | one line in cpp/src/feat_agent/CMakeLists.txt |
| cpp/tests/tls/redirect_ported_test.cpp | tests/unit/test_tlsredirect.py (2 TESTs, both pass since the fixes) | one line in cpp/src/tls/CMakeLists.txt |
| cpp/tests/feat_actions/vault_ported_test.cpp | tests/unit/test_vault.py (8 TESTs) | glob in cpp/src/feat_actions/CMakeLists.txt (no edit) |
| cpp/tests/base/log_ported_test.cpp | tests/unit/test_redact.py test_logging_filter (1 TEST) | one line in cpp/src/base/CMakeLists.txt |
| cpp/tests/feat_auth/users_ported_test.cpp | tests/unit/test_users.py (8 TESTs) | one line in cpp/src/feat_auth/CMakeLists.txt |
| cpp/tests/feat_auth/routes_ported_test.cpp | tests/unit/test_auth_routes.py (1 TEST) | one line in cpp/src/feat_auth/CMakeLists.txt |
| cpp/tests/feat_authx/oidc_ported_test.cpp | tests/unit/test_oidc.py (8 TESTs, NOT RUN: fake_idp.py) | one line in cpp/src/feat_authx/CMakeLists.txt |
| cpp/tests/ui_suite/{uikit.hpp,uikit.cpp,main.cpp,CMakeLists.txt} | tests/harness.py, tests/ui_common.py, tests/fake_openai_server.py (UI parts) | cpp/CMakeLists.txt (4 lines, after the library loop) |
| cpp/tests/ui_suite/smoke_test.cpp | tests/ui/test_ui_smoke.py (6 TESTs) | glob in cpp/tests/ui_suite/CMakeLists.txt |
| cpp/tests/ui_suite/rules_test.cpp | tests/ui/test_ui_rules.py (2 TESTs) | same |
| cpp/tests/ui_suite/small_pages_test.cpp | test_ui_chat_commands, test_ui_dataops, test_ui_api, test_ui_idle (7 TESTs) | same |
| cpp/tests/ui_suite/pages2_test.cpp | test_ui_projects, test_ui_runs, test_ui_lanserve, test_ui_knowledgex (10 TESTs) | same |
| cpp/tests/ui_suite/insights_test.cpp | tests/ui/test_ui_insights.py (7 TESTs) | same |
| cpp/tests/ui_suite/access_ported_test.cpp | tests/unit/test_access_policy.py test_required_role (1 TEST, 52 rows) | same |
| cpp/tests/ui_suite/auth_routes_ported_test.cpp | tests/unit/test_auth_routes.py server-level parts (7 TESTs) | same |

The UI suite (`test_ui_suite`, ctest `ui_suite`, label `ui`, skip code 77) drives the installed Google Chrome
(or `$ASTRALA_BROWSER`) over the DevTools protocol on `--remote-debugging-pipe` against the real `astrala-server`
on a random loopback port, with ASTRALA_DATA, ASTRALA_MODELS, HOME and TMPDIR in `.test-data/tests-unit/<build>-ui/`.
The brief named an existing `astrala_cdp` library; the tree has none (it exists only in the `engine-conversion-snapshot`
tag, unfinished), so the suite carries a small CDP client of its own in uikit.cpp. `ASTRALA_SERVER_BIN` overrides the
server binary. Deliberate differences from Playwright: `get_by_role` / `get_by_text` are approximated (accessible
name = aria-label, aria-labelledby, label, else text with `[aria-hidden=true]` icon ligatures removed;
case-insensitive substring unless exact); `fill` is focus + select + `Input.insertText`; clicks are real mouse
events at the element centre, retried until the hit test lands on the element (Playwright's actionability wait);
screenshots go to the scratch folder. test_ui_projects accepts `#/code/<id>` as well as `#/chat/<id>`, because
static/js now opens a project chat on the Code route.

## tests/unit

### tests/unit/test_access_policy.py

| Python test | C++ |
|---|---|
| test_required_role | ported: ui_suite/access_ported_test.cpp test_required_role (all 52 rows, by the guard's 401/403 against the real server in server mode; admin rows checked by a builder being refused) |
| test_allowed_ranks | ported: policy_ported_allowed_ranks (app/policy_ported_test.cpp; an unknown role "root" is not representable: Role is a closed enum) |
| test_tool_policy_per_role | ported: policy_ported_tool_policy_per_role |
| test_tool_policy_local_mode_is_unrestricted | ported: policy_ported_tool_policy_local_mode_is_unrestricted |
| test_builders_can_author_code_switch | ported: policy_ported_builders_can_author_code_switch |
| test_agent_visibility_and_editing | ported: policy_ported_agent_visibility_and_editing |

### tests/unit/test_actions.py
C++ files citing it: feat_agent/seams_test.cpp feat_actions/engine_test.cpp feat_actions/with_agent/bridge_test.cpp

| Python test | C++ |
|---|---|
| test_bad_base_urls_refused_in_server_mode | already covered by bad_base_urls_refused_in_server_mode (feat_actions/engine_test.cpp) |
| test_local_address_only_explicit_and_local_mode | already covered by local_address_only_explicit_and_local_mode (feat_actions/engine_test.cpp) |
| test_plain_credentials_refused | already covered by plain_credentials_refused (feat_actions/engine_test.cpp) |
| test_action_validation | already covered by action_validation (feat_actions/engine_test.cpp) |
| test_template_mapping | verified: template_mapping_and_hostile_values (feat_actions/engine_test.cpp) |
| test_extraction | already covered by extraction (feat_actions/engine_test.cpp) |
| test_execute_bearer_masks_echoed_secret | already covered by execute_bearer_masks_echoed_secret (feat_actions/engine_test.cpp) |
| test_api_key_in_query_and_basic_masked | already covered by api_key_in_query_and_basic_masked (feat_actions/engine_test.cpp) |
| test_other_users_secret_not_resolvable | already covered by other_users_secret_not_resolvable (feat_actions/engine_test.cpp) |
| test_oauth2_client_credentials_cached | already covered by oauth2_client_credentials_cached (feat_actions/engine_test.cpp) |
| test_guard_refuses_private_and_mixed_dns_and_other_hosts | verified: guard_refuses_private_mixed_dns_and_other_hosts (engine_test.cpp) + ported: actions_ported_guard_never_reaches_private_addresses (the final "nothing reached 10.0.0.5 / 169.254.169.254" check) |
| test_redirects_same_origin_only | verified: redirects_same_origin_only_and_secrets_never_follow (engine_test.cpp; http instead of https, every recorded request's Host is api.example.com) |
| test_response_size_cap | verified: response_size_cap_and_gzip (engine_test.cpp) |
| test_openapi_operations_to_actions | already covered by openapi_operations_to_actions (feat_actions/engine_test.cpp) |
| test_openapi_yaml_safe_and_hostile_documents | already covered by openapi_yaml_safe_and_hostile_documents (feat_actions/engine_test.cpp) |

### tests/unit/test_actions_triggers.py

| Python test | C++ |
|---|---|
| test_valid_schedules | ported: triggers_ported_valid_schedules (all 8 parameters) |
| test_bad_or_too_frequent_schedules | ported: triggers_ported_bad_or_too_frequent_schedules (all 12 parameters) |
| test_next_fire | ported: triggers_ported_next_fire |
| test_signature_verification | ported: triggers_ported_signature_verification (T.sign -> sign_body with the timestamp as text) |
| test_rate_limiter | ported: triggers_ported_rate_limiter |
| test_payload_text | ported: triggers_ported_payload_text |
| test_folder_snapshot_and_validation | ported: triggers_ported_folder_snapshot_and_validation |
| test_clean_trigger | ported: triggers_ported_clean_trigger |

### tests/unit/test_activity_map.py
Dropped: runs static/js/pages/studio/activity.js in node; browser JavaScript, not C++ behaviour.

| Python test | C++ |
|---|---|
| test_full_turn_nodes_order_states_and_details | dropped: runs static/js/pages/studio/activity.js in node; browser JavaScript, not C++ behaviour |
| test_live_states_before_the_turn_ends | dropped: runs static/js/pages/studio/activity.js in node; browser JavaScript, not C++ behaviour |
| test_no_topic_general_answer_and_error | dropped: runs static/js/pages/studio/activity.js in node; browser JavaScript, not C++ behaviour |
| test_filters_keep_structure_nodes | dropped: runs static/js/pages/studio/activity.js in node; browser JavaScript, not C++ behaviour |
| test_trace_fills_in_what_live_events_lack | dropped: runs static/js/pages/studio/activity.js in node; browser JavaScript, not C++ behaviour |
| test_missing_facts_say_not_recorded | dropped: runs static/js/pages/studio/activity.js in node; browser JavaScript, not C++ behaviour |

### tests/unit/test_analytics_scope.py
C++ files citing it: feat_chats/units_test.cpp

| Python test | C++ |
|---|---|
| test_summary_scope | verified: analytics_summary_scope_table (feat_chats/units_test.cpp; all 10 parameters) |
| test_exports_respect_scope | already covered by analytics_exports_respect_scope (feat_chats/units_test.cpp) |
| test_filter_lists_name_only_the_accounts_own_agents_and_models | already covered by analytics_filter_lists_name_only_the_accounts_own_agents_and_models (feat_chats/units_test.cpp) |

### tests/unit/test_apicompat.py
C++ files citing it: feat_auth/units_test.cpp feat_apicompat/shapes_test.cpp

| Python test | C++ |
|---|---|
| test_anthropic_request_translation | already covered by anthropic_request_translation (feat_apicompat/shapes_test.cpp) |
| test_anthropic_thinking_maps_to_effort | already covered by anthropic_thinking_maps_to_effort (feat_apicompat/shapes_test.cpp) |
| test_anthropic_tool_choice | verified: anthropic_tool_choice_and_invalid_bodies (feat_apicompat/shapes_test.cpp) |
| test_anthropic_stream_event_order_and_accumulation | already covered by anthropic_stream_event_order_and_accumulation (feat_apicompat/shapes_test.cpp) |
| test_anthropic_reasoning_hidden_unless_requested_and_stop_reasons | already covered by anthropic_reasoning_hidden_unless_requested_and_stop_reasons (feat_apicompat/shapes_test.cpp) |
| test_stop_scanner_holds_back_only_a_possible_prefix | already covered by stop_scanner_holds_back_only_a_possible_prefix (feat_apicompat/shapes_test.cpp) |
| test_ollama_messages_tool_ids_and_images | already covered by ollama_messages_tool_ids_and_images (feat_apicompat/shapes_test.cpp) |
| test_ollama_options_and_think | already covered by ollama_options_and_think (feat_apicompat/shapes_test.cpp) |
| test_ollama_collector_chat_and_generate | already covered by ollama_collector_chat_and_generate (feat_apicompat/shapes_test.cpp) |
| test_responses_translation_and_events | already covered by responses_translation_and_events (feat_apicompat/shapes_test.cpp) |
| test_old_api_keys_table_is_migrated | ported: apikeys_ported_old_api_keys_table_is_migrated |
| test_key_limits_validation_and_update | verified: users_update_api_key_and_count_use (feat_auth/units_test.cpp; creation shape, update, other account refused, count_api_key_use) + ported: apikeys_ported_key_limits_validated_at_creation (the five bad limits at creation; units_test checks them at update) |
| test_authenticate_x_api_key_and_no_cookie_fallback | ported: apikeys_ported_authenticate_x_api_key_and_no_cookie_fallback (AuthService.authenticate(request) -> AuthCore::principal_for_headers; via, key id, Bearer, the three bad keys next to a valid session) |
| test_local_mode_keys_are_optional_but_checked | ported: apikeys_ported_local_mode_keys_are_optional_but_checked |

### tests/unit/test_appupdate.py
C++ files citing it: feat_helpers/appupdate_test.cpp feat_helpers/routes_test.cpp

| Python test | C++ |
|---|---|
| test_version_order | already covered by appupdate_version_order |
| test_version_rejected | verified: appupdate_version_order (310 / None are Python typing) |
| test_app_version_is_valid | ported: appupdate_ported_app_version_is_valid |
| test_rfc8032_vectors | already covered by ed25519_rfc8032_vectors (also ed25519_sign_rfc8032_vectors) |
| test_good_feed | ported: appupdate_ported_good_feed_any_key_order, appupdate_feed_parsing_matches_python |
| test_signature_rejections | ported: appupdate_ported_signature_rejections |
| test_size_json_and_type_rejections | verified: appupdate_feed_parsing_matches_python |
| test_not_configured_fetches_nothing | already covered by test_not_configured_fetches_nothing (integration_suite); also appupdate_updater_flow |
| test_check_offers_newer_and_skip_remind | verified: appupdate_updater_flow; fetch arguments and checked_at in appupdate_ported_updater_details |
| test_critical_cannot_be_skipped_but_can_be_postponed | verified: appupdate_updater_flow (skip answers 409 where Python raised PermissionError) |
| test_equal_and_older_versions_not_offered | verified: appupdate_updater_flow, appupdate_ported_updater_details (no prompt) |
| test_platform_and_minimum_os | verified: appupdate_updater_flow |
| test_errors_are_plain_and_keep_last_result | verified: appupdate_updater_flow, appupdate_ported_updater_details |
| test_non_admin_sees_no_prompt | verified: appupdate_updater_flow |
| test_daily_limit | verified: appupdate_updater_flow; manual check not moving the clock in appupdate_ported_updater_details |
| test_config_sources | verified: appupdate_config_sources_and_seam, appupdate_ported_config_and_seam_details |
| test_user_agent_says_only_version_and_platform | verified: appupdate_config_sources_and_seam |
| test_loopback_seam_only_from_environment_and_not_bundled | verified: appupdate_config_sources_and_seam, appupdate_ported_config_and_seam_details |
| test_fetch_refuses_non_https | verified: appupdate_config_sources_and_seam, appupdate_ported_config_and_seam_details |
| test_tool_keygen_refuses_repo_and_writes_0600 | verified: feed_tool_keys_sign_verify_and_tamper, feed_tool_refusals (C++ sign_update_feed tool) |

### tests/unit/test_appx.py

| Python test | C++ |
|---|---|
| test_contrast_reference_values | ported: appx_ported_contrast_reference_values (ValueError for "red" = hex_colour_ok false) |
| test_palette_is_aa_for_named_colours | ported: appx_ported_palette_is_aa_for_named_colours |
| test_palette_is_aa_for_random_colours | ported: appx_ported_palette_is_aa_for_random_colours (std::mt19937(7), not Python's sequence) |
| test_clean_prefs_accepts_and_rejects | ported: appx_ported_clean_prefs_accepts_and_rejects |
| test_prefs_are_per_user | already covered by test_server_mode_prefs_are_per_user (integration_suite/test_appx_server.cpp) |
| test_lock_state_machine | already covered by appx_lock_state_machine (feat_appmgmt/appx_test.cpp) |
| test_lock_on_start_and_server_mode | ported: appx_ported_lock_on_start_and_server_mode |
| test_sw_source_has_version_and_no_api_caching | ported: appx_ported_sw_source_has_version_and_no_api_caching |
| test_manifest_is_valid | ported: appx_ported_manifest_is_valid |
| test_launch_agent_plist | ported: appx_ported_launch_agent_plist (astrala-server binary, not python3 server.py) |
| test_every_locale_has_every_shell_key | ported: appx_ported_every_locale_has_every_shell_key |
| test_i18n_module_fallback_in_node | ported: appx_ported_i18n_module_fallback_in_node (node through astrala::proc; skipped without node, as Python) |
| test_theme_presets_meet_aa | ported: appx_ported_theme_presets_meet_aa |

### tests/unit/test_appx_launcher.py

| Python test | C++ |
|---|---|
| test_make_app_builds_bundle_into_test_data | dropped: deploy/macos/make_app.sh (the launcher bundle that ran the Python server) is removed; its replacement build_app.sh does a full Release build, astrala-pack and a .dmg — not a unit-sized test |

### tests/unit/test_audiogen.py
Partly dropped: voice enrolment / cloning and TTS cases dropped (removed, NOPY.md); music job path moves to acestep.cpp (engines builder).
C++ files citing it: feat_helpers/host_test.cpp media/audio_test.cpp

| Python test | C++ |
|---|---|
| test_hook_classifies_music | dropped: MLX music repos (counterpart for ACE-Step GGUF: audio_classify_hook, audio_registry_is_gguf_acestep_only) |
| test_hook_leaves_speech_and_chat_alone | dropped: MLX TTS classification (TTS removed) |
| test_find_snapshot_prefers_pinned_and_checks_shards | dropped: MLX snapshot lookup (counterpart: music_models_ready_only_with_every_file_and_no_pickle) |
| test_worker_splits_long_text | dropped: Python TTS worker (TTS removed) |
| test_request_validation | already covered by customtool_http_request_validation (helperkit/customtool_test.cpp) |
| test_request_defaults_and_not_ready | dropped: MLX music/speech request defaults (counterpart: audio_request_fields) |
| test_prepare_reference_trims_and_checks | dropped: voice-cloning reference clips (voice cloning removed) |
| test_speech_job_library_and_ownership | dropped: TTS jobs (TTS removed; library ownership counterpart: ownership_table_two_accounts) |
| test_music_and_song_jobs | dropped: MLX music through the Python fake engine (counterpart: music_runs_lm_then_synth_and_reads_the_wav) |
| test_voice_enrolment_clone_cache_and_isolation | dropped: voice cloning removed (speak_and_voices_are_gone checks the routes are gone) |
| test_cancel_error_silence_quota_and_pending | dropped: TTS jobs (counterparts: cancel_running_job, pending_job_limits, one_heavy_job_at_a_time_fifo_and_cancel, storage_cap_round6_x8_and_quota) |
| test_status_route_hides_admin_fields | dropped: Python FastAPI wiring of the MLX service (counterparts: status_routes_shapes, engine_errors_are_admin_only_round6_g11) |
| test_unsafe_snapshot_is_not_ready | dropped: pocket-tts MLX snapshot (counterpart: music_models_ready_only_with_every_file_and_no_pickle) |
| test_worker_refuses_pickle_and_remote_code | dropped: Python worker source check (worker deleted) |
| test_downloads_skip_pickle_and_code | dropped: Python source-text check of audiogen.py / audiogen_worker.py |

### tests/unit/test_audioin.py
C++ files citing it: media/audio_test.cpp media/sniff_test.cpp

| Python test | C++ |
|---|---|
| test_sniff_by_content_not_name | verified: sniff_audioin_python_cases (media/sniff_test.cpp) + ported: audioin_ported_sniff_wav (the wav case) |
| test_normalize_to_16k_mono_and_limits | verified: audio_audioin_normalize_python_cases (media/audio_test.cpp) |
| test_duration_cap | verified: audio_audioin_normalize_python_cases (two-second clip, 1 s cap, 413) |
| test_m4a_and_flac_decode_without_ffmpeg | verified: audio_audioin_normalize_python_cases (afconvert-made fixtures tone.m4a / tone.flac, 0.9 < s < 1.2) |
| test_store_owner_only_and_delete | ported: audioin_ported_store_owner_only_and_delete (feat_audio3d/audioin_ported_test.cpp; media.find_file checked through Clips::get) |
| test_account_storage_cap | not ported: kMaxAccountBytes is a compile-time constant (512 MiB) with no test seam; needs a seam in feat_audio3d (request to "fixes") |
| test_sweep_follows_chats_and_delete_my_data | ported: audioin_ported_sweep_follows_chats (the "delete my data" half: delete_my_data_removes_audio_clips_chats_and_old_voice_and_3d_data, feat_dataops/media_delete_test.cpp — not compared per assertion) |
| test_model_without_audio_reads_a_marked_transcript | ported: audioin_ported_model_without_audio_reads_a_marked_transcript (Clips::attach as the agent calls it) |
| test_model_that_hears_gets_the_audio_part | ported: audioin_ported_model_that_hears_gets_the_audio_part (part shape: audio_part_shapes_and_refusals) |
| test_someone_elses_clip_is_not_used | ported: audioin_ported_someone_elses_clip_is_not_used |
| test_compaction_uses_the_transcript_even_for_a_model_that_hears | ported: audioin_ported_compaction_uses_the_transcript (attach with audio_ok=false, what the compact run passes; the compact run itself not driven) |
| test_openai_part_refuses_paths_outside_media | verified: audio_part_shapes_and_refusals (feat_providers/stream_test.cpp) + ported: audioin_openai_part_refuses_non_audio_data_urls |
| test_native_detection_reads_llamacpp_props_and_reported_caps | ported: audioin_ported_native_detection_reported_caps (lmstudio / ollama / unknown / empty; the llama.cpp /props branch needs the local-models package: not ported) |

### tests/unit/test_auth_routes.py
C++ files citing it: feat_authx/routes_test.cpp feat_auth/routes_test.cpp feat_auth/units_test.cpp

| Python test | C++ |
|---|---|
| test_login_json_ok_sets_a_hardened_cookie | already covered by route_login_json_ok_sets_a_hardened_cookie (feat_auth/routes_test.cpp) |
| test_login_form_flow | already covered by route_login_form_flow (feat_auth/routes_test.cpp) |
| test_login_form_needs_its_token | already covered by route_login_form_needs_its_token (feat_auth/routes_test.cpp) |
| test_bad_login_is_generic_and_does_not_enumerate | already covered by route_bad_login_is_generic_and_does_not_enumerate (feat_auth/routes_test.cpp) |
| test_lockout_after_repeated_failures_same_for_unknown_addresses | already covered by route_lockout_after_repeated_failures_same_for_unknown_addresses (feat_auth/routes_test.cpp) |
| test_failures_inside_window_only_and_success_resets | already covered by route_failures_inside_window_only_and_success_resets (feat_auth/routes_test.cpp) |
| test_per_ip_rate_limit | already covered by route_per_ip_rate_limit (feat_auth/routes_test.cpp) |
| test_admin_can_unlock | already covered by route_admin_can_unlock (feat_auth/routes_test.cpp) |
| test_session_rotation_on_login | verified: route_session_rotation_and_fixation (feat_auth/routes_test.cpp) |
| test_session_fixation_is_impossible | verified: route_session_rotation_and_fixation |
| test_polling_with_an_idle_header_does_not_keep_the_session | verified: route_idle_header_and_expiry |
| test_an_active_page_and_clients_without_the_header_count_as_activity | ported: route_ported_odd_idle_headers_count_as_activity (feat_auth/routes_ported_test.cpp) plus route_idle_header_and_expiry |
| test_default_lifetimes_are_short | verified: sessions_defaults_are_30_minutes_and_12_hours (feat_auth/units_test.cpp) |
| test_idle_expiry | already covered by sessions_idle_expiry (feat_auth/units_test.cpp) |
| test_absolute_expiry | already covered by route_absolute_expiry (feat_auth/routes_test.cpp) |
| test_logout | already covered by test_server_mode_login_roles_and_logout (ui_suite/smoke_test.cpp) |
| test_logout_all | already covered by route_logout_all (feat_auth/routes_test.cpp) |
| test_disabled_user_is_signed_out_at_once | already covered by route_disabled_user_is_signed_out_at_once (feat_auth/routes_test.cpp) |
| test_csrf_required_for_cookie_mutations | already covered by route_csrf_required_for_cookie_mutations (feat_auth/routes_test.cpp) |
| test_csrf_not_required_for_api_keys | already covered by route_csrf_not_required_for_api_keys (feat_auth/routes_test.cpp) |
| test_cross_origin_requests_are_refused | ported: ui_suite/auth_routes_ported_test.cpp test_cross_origin_requests_are_refused (real server; PUT /api/me/settings stands in for the test-only /api/echo, same origin is the server's own) |
| test_api_key_lifecycle | already covered by routes_api_key_lifecycle (feat_authx/routes_test.cpp) |
| test_api_key_of_disabled_user_stops_working | ported: ui_suite/auth_routes_ported_test.cpp test_api_key_of_disabled_user_stops_working (deliberate: the key is checked on /v1/models; the real server only lets keys use /v1 and /ollama, the Python test app had no such guard) |
| test_admin_routes_refuse_other_roles | already covered by route_admin_routes_refuse_other_roles (feat_auth/routes_test.cpp) |
| test_admin_routes_refuse_anonymous_and_api_keys | already covered by route_admin_routes_refuse_anonymous_and_api_keys (feat_auth/routes_test.cpp) |
| test_admin_manages_users | already covered by route_admin_manages_users (feat_auth/routes_test.cpp) |
| test_last_admin_protection_through_the_api | already covered by route_last_admin_protection_through_the_api (feat_auth/routes_test.cpp) |
| test_admin_created_user_gets_a_setup_link_and_reset_flow | ported: ui_suite/auth_routes_ported_test.cpp test_admin_created_user_gets_a_setup_link_and_reset_flow (every assertion, against the real server) |
| test_invitation_flow | already covered by routes_invitation_flow (feat_authx/routes_test.cpp) |
| test_invitation_expires_and_open_invite_lets_invitee_choose_email | ported: ui_suite/auth_routes_ported_test.cpp test_open_invite_lets_invitee_choose_email_and_registration_modes; expiry (fake clock) by users_ported_invitation_rules (feat_auth/users_ported_test.cpp) |
| test_registration_modes | ported: ui_suite/auth_routes_ported_test.cpp test_open_invite_lets_invitee_choose_email_and_registration_modes |
| test_open_registration | already covered by routes_open_registration (feat_authx/routes_test.cpp) |
| test_closed_registration_refuses_invitations | ported: ui_suite/auth_routes_ported_test.cpp test_closed_registration_refuses_invitations |
| test_safe_next_rejects | verified: safe_next_rejects_and_accepts (feat_auth/units_test.cpp, all 33 values and more) |
| test_safe_next_accepts_same_site_paths | verified: safe_next_rejects_and_accepts (all 9 values; safe_next(5) is Python typing) |
| test_login_never_redirects_off_site | already covered by route_login_never_redirects_off_site (feat_auth/routes_test.cpp) |
| test_anonymous_page_requests_go_to_login_with_a_safe_next | verified: route_anonymous_requests_and_login_page_errors |
| test_change_password | already covered by route_change_password (feat_auth/routes_test.cpp) |
| test_change_password_guessing_is_throttled | already covered by route_change_password_guessing_is_throttled (feat_auth/routes_test.cpp) |
| test_totp_enrol_login_and_replay | ported: ui_suite/auth_routes_ported_test.cpp test_totp_enrol_and_removal (enrolment and removal routes, real clock) plus route_totp_login_and_replay (login, replay, HTML form) |
| test_wrong_totp_codes_count_towards_lockout | verified: route_wrong_totp_codes_count_towards_lockout_and_totp_switch |
| test_totp_can_be_switched_off_globally | ported: ui_suite/auth_routes_ported_test.cpp test_totp_can_be_switched_off_globally (404 enrolment) plus route_wrong_totp_codes_count_towards_lockout_and_totp_switch |
| test_me_reports_tools_and_quotas | already covered by route_me_reports_tools_and_quotas (feat_auth/routes_test.cpp) |
| test_settings_roundtrip_and_limits | already covered by route_settings_roundtrip_and_limits (feat_auth/routes_test.cpp) |
| test_local_mode_has_no_accounts_ui | already covered by route_local_mode_has_no_accounts_ui (feat_auth/routes_test.cpp) |
| test_principal_roles | ported: policy_ported_principal_roles (app/policy_ported_test.cpp; repr and unknown roles are not representable) |
| test_secure_cookies_use_the_host_prefix | already covered by route_secure_cookies_use_the_host_prefix (feat_auth/routes_test.cpp) |
| test_service_wiring_and_maintenance | already covered by service_wiring_and_maintenance (feat_auth/units_test.cpp) |

### tests/unit/test_bench.py

| Python test | C++ |
|---|---|
| test_bench_runs_cold_and_records | ported: bench_ported_runs_cold_and_records. Not ported: `len(p.seen) == 3 and long prompt > 5 x short` (the C++ fake records the prompts but has no accessor; the three requests are checked through params()) |
| test_bench_records_failure_and_cancel | ported: bench_ported_records_failure_and_cancel |

### tests/unit/test_bundled_app.py
Dropped: Python packages in the Mac bundle / pip updates (no bundled Python).

| Python test | C++ |
|---|---|
| test_pip_components_are_refused_when_bundled | dropped: Python packages in the Mac bundle / pip updates (no bundled Python) |
| test_workspace_follows_the_environment | dropped: Python packages in the Mac bundle / pip updates (no bundled Python) |
| test_server_stops_when_its_parent_app_is_gone | dropped: Python packages in the Mac bundle / pip updates (no bundled Python) |

### tests/unit/test_chatcore.py
C++ files citing it: feat_chats/units_test.cpp feat_chats/routes_test.cpp

| Python test | C++ |
|---|---|
| test_migration_from_phase1_database | ported: chatcore_migration_from_phase1_database (feat_chats/chatcore_ported_test.cpp) |
| test_org_fields_roundtrip_and_unknown_fields | already covered by org_fields_roundtrip_and_unknown_fields (feat_chats/units_test.cpp) |
| test_list_filters_sort_and_facets | already covered by list_filters_sort_and_facets (feat_chats/units_test.cpp) |
| test_update_meta_keeps_updated_and_transcript | already covered by update_meta_keeps_updated_and_transcript (feat_chats/units_test.cpp) |
| test_purge_global_agent_forever_and_keep | ported: chatcore_purge_global_agent_forever_and_keep |
| test_retention_plan_reads_settings_and_agents | ported: chatcore_retention_plan_reads_settings_and_agents (Python stores retention_days=5 directly; the C++ settings store drops a value outside the allowed list, so the test checks the plan against whatever the store holds) |

### tests/unit/test_chatcore_agent.py

| Python test | C++ |
|---|---|
| test_options_reach_params_when_supported | ported: chatcore_options_reach_params_when_supported (feat_agent/chatcore_agent_ported_test.cpp) |
| test_unsupported_options_are_reported_once_not_dropped_silently | ported: chatcore_unsupported_options_are_reported_once_not_dropped_silently |
| test_invalid_options_refuse_the_run | ported: chatcore_invalid_options_refuse_the_run (the C++ run may open with "start" before the error) |
| test_stop_strings_cut_the_stream | ported: chatcore_stop_strings_cut_the_stream (fake.closed == sink refused once) |
| test_prefill_native | ported: chatcore_prefill_native |
| test_prefill_fallback_instruction | ported: chatcore_prefill_fallback_instruction |
| test_continue_native_merges_into_one_message | ported: chatcore_continue_native_merges_into_one_message |
| test_continue_fallback_and_nothing_to_continue | ported: chatcore_continue_fallback_and_nothing_to_continue |
| test_temporary_stores_nothing | ported: chatcore_temporary_stores_nothing |
| test_cwd_rules | already covered by ws_hook_output_capped_and_cwd_rules (feat_workspace/engine_test.cpp) |
| test_files_are_attached_to_the_user_turn | ported: chatcore_files_are_attached_to_the_user_turn |
| test_unknown_chat_fields_survive_a_run | ported: chatcore_unknown_chat_fields_survive_a_run (list_sessions(ids)["pinned"] is the chats store: list_filters_sort_and_facets) |

### tests/unit/test_chatcore_providers.py

| Python test | C++ |
|---|---|
| test_openai_compatible_shapes | ported: chatcore_openai_compatible_shapes (feat_providers/chatcore_providers_ported_test.cpp) |
| test_llamacpp_shapes | ported: chatcore_llamacpp_shapes |
| test_ollama_native_shape | ported: chatcore_ollama_native_shape |
| test_declared_features | ported: chatcore_declared_features |
| test_stop_cutter | ported: chatcore_stop_cutter |

### tests/unit/test_chatx.py
C++ files citing it: buildtools/generated_data_test.cpp docs/extract_test.cpp feat_chats/routes_test.cpp

| Python test | C++ |
|---|---|
| test_docx_paragraphs_tabs_and_tables | verified: ported_chatx_expectations (docs/extract_test.cpp; r["chars"] == len(text) not repeated there) |
| test_xlsx_sheets_shared_strings_and_cached_formula_values | verified: ported_chatx_expectations (r["sheets"] list not repeated) |
| test_pdf_pages | ported: chatx_ported_pdf_pages (feat_knowledge/knowledgex_ported_test.cpp; Python's make_pdf one-page PDF: kind pdf, pages 1, text and "[page 1]") |
| test_csv_tsv_text_and_code | verified: ported_chatx_expectations |
| test_truncation_is_marked | verified: ported_chatx_expectations |
| test_unknown_binary_is_refused | verified: ported_chatx_expectations |
| test_xml_entities_are_refused | verified: ported_chatx_expectations (bomb_entities.docx, xxe.docx) |
| test_zip_bomb_is_capped | verified: ported_chatx_expectations |
| test_damaged_office_files | verified: ported_chatx_expectations (bad.docx, other.xlsx) |
| test_markdown_basics | ported: chatx_markdown_basics (feat_chats/chatx_ported_test.cpp) |
| test_markdown_is_inert_with_hostile_input | ported: chatx_markdown_is_inert_with_hostile_input |
| test_share_page_with_hostile_transcript | ported: chatx_share_page_with_hostile_transcript |
| test_compare_runs_retention | verified: maintenance_removes_old_runs (feat_chats/hostile_test.cpp; schema idempotence = the registry's script steps run at every start) |
| test_policy_covers_every_route | ported: chatx_policy_covers_every_route |

### tests/unit/test_codeenv.py

| Python test | C++ |
|---|---|
| test_browse_lists_directories_only_with_git_probe | ported: codeenv_ported_browse_lists_directories_only_with_git_probe |
| test_browse_refuses_bad_and_protected_paths | ported: codeenv_ported_browse_refuses_bad_and_protected_paths (ce.denied(~/.ssh/x) -> resolve_dir refuses ~/.ssh) |
| test_browse_caps_entries | ported: codeenv_ported_browse_caps_entries (kMaxEntries is a constant: kMaxEntries + 2 folders instead of monkeypatching 5) |
| test_recent_favourites_and_last | ported: codeenv_ported_recent_favourites_and_last |
| test_mkdir | ported: codeenv_ported_mkdir |
| test_info_git_and_project | ported: codeenv_ported_info_git_and_project |
| test_tasks_list_only_default_agent_with_cwd | ported: codeenv_ported_tasks_list_only_default_agent_with_cwd (chats + workspace features) |
| test_non_admin_refused_everywhere | ported: codeenv_ported_non_admin_refused_everywhere (server mode, a user account) |
| test_policy_is_admin | ported: codeenv_ported_policy_is_admin |

### tests/unit/test_config.py
Ported in cpp/tests/app/config_ported_test.cpp.
C++ files citing it: feat_authx/binary_test.cpp

| Python test | C++ |
|---|---|
| test_defaults_are_local_and_loopback | ported: config_ported_defaults_are_local_and_loopback |
| test_load_reads_explicit_path_and_env_path | ported: config_ported_load_reads_explicit_path_and_env_path |
| test_load_without_any_file_gives_defaults | ported: config_ported_load_without_any_file_gives_defaults |
| test_missing_or_broken_file_is_a_clear_error | ported: config_ported_missing_or_broken_file_is_a_clear_error |
| test_env_overrides | ported: config_ported_env_overrides (deliberate difference: postgresql DATABASE_URL is refused in C++, see config_refuses_postgres) |
| test_tls_env_overrides | ported: config_ported_tls_env_overrides |
| test_unknown_keys_become_warnings | ported: config_ported_unknown_keys_become_warnings |
| test_invalid_values_raise | ported: config_ported_invalid_values_raise |
| test_oidc_provider_parses_and_gets_defaults | ported: config_ported_oidc_provider_parses_and_gets_defaults |
| test_oidc_provider_validation | ported: config_ported_oidc_provider_validation |
| test_oidc_rules_across_providers | ported: config_ported_oidc_rules_across_providers |
| test_oidc_secret_from_env_and_file_and_never_in_repr | verified: client_secret_from_env_and_file (feat_authx/oidc_unit_test.cpp: env, unset env "not set", file, public client "") + ported: config_ported_oidc_secret_file_unreadable_and_never_in_errors (unreadable file "cannot read", the secret never in an error). Not portable: `cfg.oidc_secret("unknown")` (the C++ takes the provider, not its id) and repr()/str() of Config / database URL (no printable form in C++) |
| test_tools_for_roles | ported: config_ported_tools_for_roles |
| test_cookie_secure_modes | ported: config_ported_cookie_secure_modes |
| test_public_dict_has_no_secrets | ported: config_ported_public_dict_has_no_secrets |
| test_server_mode_warnings | ported: config_ported_server_mode_warnings |
| test_backends_and_trusted_networks | ported in part: config_ported_backends_and_trusted_networks (trusted_networks normal form and backend_key have no C++ API) |
| test_example_file_is_valid_and_matches_defaults | ported: config_ported_example_file_is_valid_and_matches_defaults |
| test_presets_match_oidc_module | dropped: Python-internal consistency check (two Python tuples) |

### tests/unit/test_crawler.py

| Python test | C++ |
|---|---|
| test_normalize_and_same_site | ported: crawler_ported_normalize_and_same_site |
| test_crawl_local_site | ported: crawler_ported_crawl_local_site ("# Welcome" checked as "Welcome": pages go through the plain extractor; Markdown is the knowledge store's extractor) |
| test_incremental_recrawl_uses_etag | ported: crawler_ported_incremental_recrawl_uses_etag (+ every page request of the second run carries If-None-Match) |
| test_page_limit_and_progress | ported: crawler_ported_page_limit_and_progress |
| test_server_mode_refuses_private_and_redirect_to_private | ported: crawler_ported_server_mode_refuses_private_and_redirect_to_private (the public name resolves through kbtest::client_to instead of monkeypatching netguard) |
| test_crawl_source_through_knowledge | not verified per assertion: the crawl through the knowledge store is covered over HTTP by test_local_knowledgex_server-style checks in integration_suite/test_knowledgex_server.cpp (search hit url and title, robots honoured), but the source state counters (`pages == 4`, `new == 4`, then `unchanged == 4` on re-index) are not checked anywhere found |

### tests/unit/test_dataops.py
C++ files citing it: feat_dataops/archive_test.cpp

| Python test | C++ |
|---|---|
| test_backup_contents_and_manifest | already covered by cpp_backup_contents_and_manifest (feat_dataops/archive_test.cpp) |
| test_exclude_large_parts | verified: exclude_parts_secrets_confirmation_and_encryption |
| test_secrets_need_password_or_second_confirmation | verified: exclude_parts_secrets_confirmation_and_encryption |
| test_encryption_round_trip_and_wrong_password | verified: exclude_parts_secrets_confirmation_and_encryption + attacks_refused_with_python_messages (enc_wrong / enc_empty_pw with Python's texts) |
| test_encryption_detects_tampering_and_truncation | verified: attacks_refused_with_python_messages (enc_flip_* / enc_trunc_* variants of Python's encrypted archive, Python's messages) |
| test_restore_on_fresh_folder_keeps_current_secrets | verified: python_plain_backup_restores_in_cpp_keeping_current_secrets |
| test_restore_older_schema_is_migrated | verified: restore_of_an_older_database_is_usable_at_once (streaming_test.cpp), cpp_backup_restores_in_cpp_on_fresh_folder_and_older_schema_migrates — not compared line by line |
| test_valid_minimal_archive | verified: attacks_refused_with_python_messages (ok.zip) |
| test_refuses_bad_names | verified: attacks_refused_with_python_messages (badname00-22, Python's messages) |
| test_refuses_links_and_devices | verified: attacks_refused_with_python_messages (special0-4) |
| test_refuses_zip_bomb_ratio | verified: attacks_refused_with_python_messages (bomb.zip, gigabomb.zip) |
| test_refuses_oversized_member_total_and_count | ported: dataops_ported_refuses_oversized_member_total_and_count (feat_dataops/dataops_ported_test.cpp) |
| test_refuses_manifest_problems | verified: attacks_refused_with_python_messages (nomanifest, format, schema, fversion, unlisted, missing, junk) |
| test_hash_mismatch_detected_at_extract | verified: attacks_refused_with_python_messages (hash.zip at stage, nothing left behind; Python's separate extract() call has no public C++ counterpart) |
| test_backup_names_are_checked | verified: backup_names_are_checked_and_rotation |
| test_rotation | already covered by test_scheduled_backup_rotation (integration_suite/test_dataops.cpp) |
| test_export_user_only_own_data | verified: export_user_only_own_data_matches_python |
| test_delete_user_data | verified: delete_user_data_removes_only_that_account |

### tests/unit/test_deploy_artifacts.py

| Python test | C++ |
|---|---|
| test_example_configs_load_without_warnings | ported: deploy_example_configs_load_without_warnings (app/deploy_artifacts_ported_test.cpp; oidc_secret() = the provider names a secret source) |
| test_server_example_is_a_proxied_server_with_entra_google_and_local_accounts | ported: deploy_server_example_is_a_proxied_server_with_entra_google_and_local_accounts |
| test_server_example_tls_alternative_is_valid | ported: deploy_server_example_tls_alternative_is_valid |
| test_every_config_key_in_the_guide_exists | ported: deploy_every_config_key_in_the_guide_exists ("known" = some section accepts the key without an unknown-setting warning; a block the validator refuses as a whole is skipped) |
| test_guide_mentions_every_oidc_preset_and_the_callback | ported: deploy_guide_mentions_every_oidc_preset_and_the_callback (preset ids copied from astrala/auth/oidc.py PRESETS) |
| test_server_requirements_are_requirements_minus_mlx | dropped: Python packaging (requirements*.txt) |
| test_dockerfile_references_existing_files_and_runs_unprivileged | dropped: Docker (Dockerfile removed) |
| test_dockerignore_keeps_data_and_secrets_out | dropped: Docker (.dockerignore removed) |
| test_compose_file | dropped: Docker (docker-compose.yml removed) |
| test_nginx_conf | ported: deploy_nginx_conf |
| test_caddyfile | ported: deploy_caddyfile |
| test_launchd_plist | ported: deploy_launchd_plist (without the ".venv/bin/python server.py" argument check; the file still has that Python launch line) |
| test_systemd_unit | ported: deploy_systemd_unit (without the "server.py in ExecStart" check; the file still runs .venv/bin/python server.py) |
| test_make_dev_cert_requires_a_directory | ported: deploy_make_dev_cert_requires_a_directory |

### tests/unit/test_devtools.py
C++ files citing it: feat_devtools/engine_test.cpp

| Python test | C++ |
|---|---|
| test_hunks_round_trip | already covered by engine_hunks_round_trip (feat_devtools/engine_test.cpp) |
| test_hunks_random_round_trips | already covered by engine_hunks_random_round_trips (feat_devtools/engine_test.cpp) |
| test_render_hunks_shapes | verified: engine_render_hunks_shape (feat_devtools/engine_test.cpp) |
| test_resolve_in_refuses_escapes | already covered by engine_resolve_in_refuses_escapes (feat_devtools/engine_test.cpp) |
| test_tree_gitignore_and_secrets | already covered by engine_tree_gitignore_and_secrets (feat_devtools/engine_test.cpp) |
| test_roots_are_per_account | verified: engine_roots_per_account_and_settings (first half) |
| test_settings_validation | verified: engine_roots_per_account_and_settings (second half) |
| test_review_accept_reject_restores_exact_bytes | verified: engine_review_restores_exact_bytes (reject hunk, stale hash 409, reject_file of a created file, unrelated path refused) + ported: devtools_ported_review_accept_and_reject_all (accepting the last hunk ends the file's review; reject_all of a second conversation restores the exact bytes) |
| test_review_binary_whole_file_only | ported: devtools_ported_review_binary_whole_file_only |
| test_detect_commands_and_outline_and_todos | verified: engine_detect_commands_outline_todos + ported: devtools_ported_outline_lines_and_todo_text (lines of A and g, the TODO text) |
| test_parse_summary | already covered by engine_parse_summary (feat_devtools/engine_test.cpp) |
| test_scrub_env | ported: terminal_ported_scrub_env (proc::Environment::scrubbed) + terminal_ported_runner_sets_term_dumb (TERM=dumb as the runner's child sees it) |
| test_decide_rules_and_modes | ported: terminal_ported_decide_rules_and_modes (the C++ decide takes the rule engine's effect; the rule lists become "deny" / "allow") |
| test_runner_argv_no_shell_stop_and_timeout | ported: terminal_ported_runner_argv_no_shell_stop_and_timeout (also ws_runner_* in feat_workspace/runner_test.cpp) |

### tests/unit/test_devtools_routes.py
C++ files citing it: feat_devtools/routes_test.cpp

| Python test | C++ |
|---|---|
| test_flow | already covered by appupdate_updater_flow (feat_helpers/appupdate_test.cpp) |
| test_review_routes_and_session_ownership | verified in part by routes_ownership_table_two_accounts (feat_devtools/routes_test.cpp: another admin's request for the chat is 404 "No such chat") + ported: devtools_ported_review_routes_and_session_ownership (sessions list, one file with one hunk, 404 for the other account, reject over the route restores the line) |
| test_non_admin_refused_everywhere | verified: routes_there_are_31_and_each_is_admin_only (the same 31 routes; user and builder accounts get 403, anonymous 401) |

### tests/unit/test_engines.py
Partly dropped: pip job and Python-package rollback cases dropped (no Python packages); archive and version cases belong to feat_appmgmt.
C++ files citing it: netclient/fetch_test.cpp feat_appmgmt/versions_test.cpp base/fs_test.cpp

| Python test | C++ |
|---|---|
| test_parse_pypi_filters_and_sorts | ported: engines_ported_parse_pypi_filters_and_sorts |
| test_parse_github_runtime_assets_and_digest | ported: engines_ported_parse_github |
| test_parse_github_tag_prefix | ported: engines_ported_parse_github |
| test_valid_version | ported: engines_ported_valid_version_and_newer |
| test_newer | ported: engines_ported_valid_version_and_newer |
| test_register_validates | ported: engines_ported_register_validates (registering a pip: component is now refused by design) |
| test_registry_covers_requirements | dropped: Python packaging (requirements.txt, pip components); the C++ registry is checked by engines_registry |
| test_check_url_refuses | ported: engines_ported_check_url |
| test_check_url_allows | ported: engines_ported_check_url (pypi.org left the allow-list with the pip jobs) |
| test_redirect_to_foreign_host_refused | ported: engines_ported_fetch_redirect_size_and_rate_limit |
| test_size_cap_and_rate_limit | ported: engines_ported_fetch_redirect_size_and_rate_limit (cap = kJsonMax, the C++ fetch has no max_bytes argument) |
| test_fake_index_only_loopback | ported: engines_ported_fake_index_only_loopback (pip_index_url dropped with pip) |
| test_policy | ported: engines_ported_policy (the suffix match to a scheduler test was wrong) |
| test_routes_are_admin_only | verified: engines_admin_only_in_server_mode (the suffix match to an authx test was wrong) |
| test_preview_lists_changes_and_flags_core | dropped: in-app engine upgrades / pip jobs removed |
| test_version_must_be_listed_and_component_updatable | dropped: in-app engine upgrades removed (engines_maintainer_tools_install_nothing checks the refusals) |
| test_core_change_needs_confirmation | dropped: in-app engine upgrades / pip jobs removed |
| test_successful_install_and_downgrade | dropped: in-app engine upgrades / pip jobs removed |
| test_failed_self_test_rolls_back | dropped: in-app engine upgrades / pip jobs removed |
| test_one_job_at_a_time | dropped: in-app engine upgrades / pip jobs removed |
| test_zip_traversal_refused | ported: engines_ported_zip_traversal_refused |
| test_zip_symlink_escape_refused | ported: engines_ported_zip_symlinks (refused, but by docs::ZipReader, which refuses every zip symlink before archive.cpp checks the target; see the next row) |
| test_zip_good_with_internal_symlink | ported (deliberate difference: zip symlinks refused): engines_ported_zip_symlinks. Every symlink entry in a zip is refused, including one that stays inside the archive (the lead's decision of 2026-12-10). Python extracted it and kept the link. In-app engine upgrades are gone |
| test_tar_guards | ported: engines_ported_tar_guards |
| test_runtime_install_verifies_digest_and_select | dropped: in-app llama.cpp runtime install removed (engines_maintainer_tools_install_nothing: only "bundled" can be selected) |
| test_maintainer_switch | ported: engines_ported_maintainer_switch_and_update_routes |
| test_update_routes_off_by_default_list_read_only | ported: engines_ported_maintainer_switch_and_update_routes |
| test_update_routes_on_with_maintainer | ported: engines_ported_maintainer_switch_and_update_routes |
| test_setup_llama_pinned | dropped: the pinned llama.cpp download was removed (engines_setup_llama_ships_with_the_app tests what replaced it) |

### tests/unit/test_flows_model.py
C++ files citing it: feat_flows/model_test.cpp

| Python test | C++ |
|---|---|
| test_expressions | already covered by flows_pycompat_expressions (feat_flows/pycompat_test.cpp) |
| test_bad_expressions_are_refused | already covered by flows_bad_expressions_are_refused (feat_flows/model_test.cpp) |
| test_hostile_expressions_are_bounded | already covered by flows_hostile_expressions_are_bounded (feat_flows/model_test.cpp) |
| test_expression_variables_and_templates | verified: flows_variables_and_templates (feat_flows/model_test.cpp) |
| test_entities | verified: flows_entities_as_python (all 26 parameter rows) |
| test_clean_keeps_shape_and_drops_junk | already covered by flows_clean_keeps_shape_and_drops_junk (feat_flows/model_test.cpp) |
| test_validation_accepts_a_good_flow | already covered by flows_validation_accepts_a_good_flow (feat_flows/model_test.cpp) |
| test_validation_finds_problems | already covered by flows_validation_finds_problems (feat_flows/model_test.cpp) |
| test_loop_through_a_question_is_fine_and_globals_need_prefix | verified: flows_loop_through_a_question_and_globals_need_prefix |
| test_two_enabled_system_flows_of_one_kind_and_intent_needs_description | verified: flows_two_system_flows_of_one_kind_and_intent_needs_description |
| test_parse_intent | already covered by flows_parse_intent (feat_flows/model_test.cpp) |
| test_state_is_checked_against_existing_flows | already covered by flows_state_is_checked_against_existing_flows (feat_flows/model_test.cpp) |

### tests/unit/test_flows_runtime.py
C++ files citing it: feat_flows/runtime_test.cpp

| Python test | C++ |
|---|---|
| test_multi_turn_question_condition_tool | already covered by flows_multi_turn_question_condition_tool (feat_flows/runtime_test.cpp) |
| test_state_survives_a_restart_and_is_per_conversation | verified: flows_state_survives_restart_and_is_per_conversation (feat_flows/runtime_test.cpp; the "restart" is a fresh FlowRun over the same table instead of a fresh Agent object) |
| test_temporary_chat_keeps_state_in_topic_state_and_rejects_tampering | verified: flows_temporary_chat_keeps_state_client_side_and_rejects_tampering (awaiting / flow keys compared instead of the whole dict) |
| test_step_limit_stops_a_long_flow | already covered by flows_step_limit_stops_a_long_flow (feat_flows/runtime_test.cpp) |
| test_generate_node_and_custom_error_flow | already covered by flows_generate_node_and_custom_error_flow (feat_flows/runtime_test.cpp) |
| test_intent_recognition_is_cached_and_unsure_goes_to_fallback | verified: flows_intent_is_cached_and_unsure_goes_to_fallback |
| test_greeting_escalate_default_and_no_match_goes_to_model | already covered by flows_greeting_escalate_default_and_no_match_goes_to_model (feat_flows/runtime_test.cpp) |
| test_interrupt_handoff_skip_known_and_end_conversation | already covered by flows_interrupt_handoff_skip_known_and_end_conversation (feat_flows/runtime_test.cpp) |
| test_handoff_to_another_agent | verified: flows_handoff_to_another_agent_and_fail_closed ("You are billing." reaching the model is checked as the run's current agent being Billing; the other-account case is the resolver refusing the target) |
| test_old_topics_and_plain_agents_still_work | verified in part: flows_with_errors_never_run_and_plain_agents_still_work (plain agent, disabled flow). Not compared: an old-style topic ("opening hours?" -> "We open at 9.") answering before the flows of the same agent; old topics run in feat_agent, outside the flows test World |
| test_flows_with_errors_never_run | verified: flows_with_errors_never_run_and_plain_agents_still_work |

### tests/unit/test_gitops.py
C++ files citing it: feat_devtools/gitops_test.cpp

| Python test | C++ |
|---|---|
| test_stage_unstage_discard_one_hunk | ported: gitops_ported_stage_unstage_discard_one_hunk (exact index and working-tree bytes; git_status_diff_stage_commit_round_trip covers the stale hash too) |
| test_crlf_round_trip | ported: gitops_ported_crlf_round_trip |
| test_no_newline_at_eof | ported: gitops_ported_no_newline_at_eof |
| test_rename_and_binary_are_whole_file | ported: gitops_ported_rename_and_binary_are_whole_file |
| test_quoted_paths_parse | ported: gitops_ported_quoted_paths_parse (git_parse_diff_handles_quoting_renames_and_binary covers octal-quoted names) |
| test_commit_branch_log_show_stash | ported: gitops_ported_commit_branch_log_show_stash |
| test_not_a_repository | verified: git_not_a_repository_is_409 + ported: gitops_ported_not_a_repository_text (the text; the folder is made outside the checkout, as Python's tmp_path, because a folder inside it gets "inside the repository ...") |
| test_hostile_refs | ported: gitops_ported_hostile_refs (all 19 parameters; git_option_like_refs_and_revisions_are_refused has more) |
| test_hostile_paths | verified: git_rel_path_stays_inside_the_working_folder, git_paths_go_after_double_dash_as_literal_pathspecs + ported: gitops_ported_hostile_paths ("sub/../../x", ":(glob)*" literal) |
| test_hostile_repository_config_does_not_execute | verified: git_hostile_repository_runs_nothing (a superset of the planted config, hooks, attributes and every operation; the "plain git does run it" sanity step is not repeated) |

### tests/unit/test_gpu_jobs.py
C++ files citing it: proc/locks_test.cpp feat_providers/misc_test.cpp

| Python test | C++ |
|---|---|
| test_heavy_jobs_run_one_at_a_time | verified: heavy_jobs_run_one_at_a_time_in_arrival_order (proc/locks_test.cpp; also gpu_jobs_one_at_a_time_in_arrival_order in feat_providers/misc_test.cpp) |
| test_lock_is_released_when_a_job_fails | verified: heavy_gate_is_released_when_a_job_fails (proc/locks_test.cpp) |

### tests/unit/test_guardrails.py
C++ files citing it: feat_studiotest/guardrails_test.cpp

| Python test | C++ |
|---|---|
| test_defaults_are_off_and_complete | already covered by guard_defaults_are_off_and_complete (feat_studiotest/guardrails_test.cpp) |
| test_bad_configurations_are_refused_with_a_reason | already covered by guard_bad_configurations_are_refused_with_a_reason (feat_studiotest/guardrails_test.cpp) |
| test_lists_are_trimmed_and_deduplicated | already covered by guard_lists_are_trimmed_and_deduplicated (feat_studiotest/guardrails_test.cpp) |
| test_pii_is_found | already covered by guard_pii_is_found (feat_studiotest/guardrails_test.cpp) |
| test_pii_negatives | already covered by guard_pii_negatives (feat_studiotest/guardrails_test.cpp) |
| test_iban_with_a_bad_checksum_is_not_an_iban | verified: guard_pii_negatives (feat_studiotest/guardrails_test.cpp) |
| test_pii_types_are_configurable_and_custom_patterns_work | verified: guard_pii_types_configurable_and_custom_patterns (feat_studiotest/guardrails_test.cpp) |
| test_detectors_stay_fast_on_hostile_input | already covered by guard_detectors_stay_fast_on_hostile_input (feat_studiotest/guardrails_test.cpp) |
| test_blocked_phrase_is_whole_word_and_case_insensitive | verified: guard_blocked_phrase_whole_word_case_insensitive (feat_studiotest/guardrails_test.cpp) |
| test_blocked_topic_and_pattern | already covered by guard_blocked_topic_and_pattern (feat_studiotest/guardrails_test.cpp) |
| test_disabled_configuration_does_nothing | already covered by guard_disabled_configuration_does_nothing (feat_studiotest/guardrails_test.cpp) |
| test_max_input_length | already covered by guard_max_input_length (feat_studiotest/guardrails_test.cpp) |
| test_pii_input_redact_and_block | already covered by guard_pii_input_redact_and_block (feat_studiotest/guardrails_test.cpp) |
| test_output_blocked_phrase_replaces_reply | verified: guard_output_checks (feat_studiotest/guardrails_test.cpp) |
| test_output_patterns_schema_and_citation | verified: guard_output_checks (feat_studiotest/guardrails_test.cpp) |
| test_output_flag_keeps_reply_but_records | verified: guard_output_checks (feat_studiotest/guardrails_test.cpp) |
| test_output_pii_redaction | verified: guard_output_checks (feat_studiotest/guardrails_test.cpp) |
| test_injection_heuristic_flags | verified: guard_injection_heuristic (all 7 texts) (feat_studiotest/guardrails_test.cpp) |
| test_injection_heuristic_negatives | verified: guard_injection_heuristic (all 4 texts) (feat_studiotest/guardrails_test.cpp) |
| test_wrap_keeps_everything_and_cannot_be_closed_early | already covered by guard_wrap_keeps_everything_and_cannot_be_closed_early (feat_studiotest/guardrails_test.cpp) |
| test_parse_verdict | already covered by guard_parse_verdict (feat_studiotest/guardrails_test.cpp) |
| test_parse_verdict_reason_and_pass_fail | verified: guard_parse_verdict (feat_studiotest/guardrails_test.cpp) |
| test_schema_subset | already covered by guard_schema_subset (feat_studiotest/guardrails_test.cpp) |

### tests/unit/test_imagegen.py
C++ files citing it: proc/process_test.cpp feat_localmodels/rerank_test.cpp http_suite/kit/tools/fake_sd_cli.cpp

| Python test | C++ |
|---|---|
| test_classify | ported: imagegen_ported_classify_table. hub.classify is feat_localmodels::classify after IG::register_classifiers(). As in Python, a row the video hook classifies skips the type and reason checks. For the 3-D row only the task is checked (3-D generation is removed) |
| test_classify_leaves_chat_models_alone | ported: imagegen_ported_classify_leaves_chat_models_alone |
| test_turbo_detection_and_defaults | ported: imagegen_ported_turbo_detection_and_defaults |
| test_local_models_resolve_companions | ported: imagegen_ported_local_models_and_bundle_status |
| test_bundle_status | ported: imagegen_ported_local_models_and_bundle_status |
| test_sdcpp_args_turbo | ported: imagegen_ported_sdcpp_args_turbo |
| test_request_validation | ported: imagegen_ported_request_validation |
| test_request_rounds_to_multiple_of_32 | ported: imagegen_ported_request_rounding |
| test_job_runs_stores_per_user_and_frees_memory | ported: imagegen_ported_job_runs_stores_per_user (real ImageGen with the fake sd-cli). Not repeated here: unloading the managed chat model (free_memory) and the usage record (charged per image in x8_storage_cap_and_x4_usage_charged_to_the_caller) |
| test_cancel_running_and_queued | ported: imagegen_ported_cancel_running_and_queued |
| test_engine_error_is_reported | ported: imagegen_ported_engine_error_is_reported (the fake's "crash"; "exploded" was the Python FakeEngine's own text) |
| test_quota_and_pending_limit | ported: imagegen_ported_pending_limit; daily quota per account in g5_daily_quota_survives_deleting_images |
| test_retention_purges_rows_and_files | ported: imagegen_ported_retention_purges_rows_and_files |
| test_no_model_and_no_edit_support | ported: imagegen_ported_no_model_and_no_edit_support |
| test_sdcpp_process_exits_after_job_and_on_cancel | ported: imagegen_ported_sdcpp_process_exits_after_job_and_on_cancel (feat_imagegen/finalize_ported_test.cpp; fake sd-cli; the job's process group is gone after a finished job and after cancel) |
| test_child_env_has_no_secrets | ported: generation_ported_child_env_has_no_secrets (proc::Environment::engine(), which both engines use) |
| test_feature_policy_and_hook | ported: imagegen_ported_feature_policy_and_hook (finalize_ported_test.cpp: policy roles of imagegen and videogen, image classification hook, mime types) |
| test_reranker_classified_and_served_then_stopped_when_idle | ported: imagegen_ported_reranker_classified (finalize_ported_test.cpp: classified as reranker, listed as a local reranker) and, over HTTP, test_v1_rerank_through_the_local_reranker (integration_suite/test_imagegen_server.cpp; /v1/rerank served by the llama.cpp reranker child through the fake llama-server: scores, order, top_n, return_documents, 400 / 404 / 401). The /v1/rerank route was a 503 stub and now calls feat_localmodels::Reranker (builder finalize). Idle stop: rerank_idle_reap_and_group_kill (feat_localmodels/rerank_test.cpp) |
| test_every_family_resolves_its_companions | ported: imagegen_ported_every_family_resolves_its_companions |
| test_exact_sdcpp_arguments_per_family | ported: imagegen_ported_exact_sdcpp_arguments_per_family (all 8 argv vectors, exact) |
| test_qwen_image_21_arguments_unchanged | ported: imagegen_ported_qwen_image_21_arguments_unchanged |
| test_bundles_per_family | ported: imagegen_ported_bundles_per_family |
| test_strength_and_edit_only | ported: imagegen_ported_strength_parse, imagegen_ported_edit_only_and_img2img |
| test_image_job_waits_for_other_heavy_job | ported: imagegen_ported_image_job_waits_for_other_heavy_job (finalize_ported_test.cpp: holds feat_providers::heavy("video"); the image job waits, then runs once it is released) |

### tests/unit/test_insights.py
C++ files citing it: feat_runs/insights_test.cpp db/schema_test.cpp

| Python test | C++ |
|---|---|
| test_every_aggregation_handles_empty_data | already covered by insights_every_aggregation_handles_empty_data (feat_runs/insights_test.cpp) |
| test_empty_values | verified: insights_every_aggregation_handles_empty_data |
| test_bounds_are_capped_and_ordered | already covered by insights_bounds_are_capped_and_ordered (feat_runs/insights_test.cpp) |
| test_latency_components | verified: insights_latency_components_queue_and_scope (`missing == ["queue"]` checked as one entry) |
| test_latency_queue_column_when_recorded | verified: insights_latency_components_queue_and_scope (queue part; the reply's `load == 6.0` is not re-checked there) |
| test_latency_scope | verified: insights_latency_components_queue_and_scope (scope part) |
| test_heatmap_time_zone_boundaries | already covered by insights_heatmap_time_zone_boundaries (feat_runs/insights_test.cpp) |
| test_context_growth | already covered by insights_context_growth (feat_runs/insights_test.cpp) |
| test_tokens_by_each_dimension_and_csv | already covered by insights_tokens_by_each_dimension_and_csv (feat_runs/insights_test.cpp) |
| test_parse_quant | verified: insights_parse_quant_and_groups (all 7 parameters) |
| test_quantization_groups | verified: insights_parse_quant_and_groups (second variant's quant "Q8_0" not checked by name; its memory_gb is) |
| test_ratings_series_and_ownership | already covered by insights_ratings_series_and_ownership (feat_runs/insights_test.cpp) |
| test_size_class_and_energy_cost | verified: insights_size_class_energy_and_prefs |
| test_prefs_validation | already covered by appx_prefs_validation (feat_appmgmt/appx_test.cpp) |
| test_admin_usage | already covered by insights_admin_usage (feat_runs/insights_test.cpp) |
| test_alert_validation | verified: insights_alert_validation_and_evaluation |
| test_alert_evaluation | verified: insights_alert_validation_and_evaluation |
| test_reports_write_list_prune_and_path_guard | verified: insights_reports_write_list_prune_path_guard_and_escaping (list order checked by its newest entry and the count) |
| test_memory_timeline_and_purge | already covered by insights_memory_timeline_and_purge (feat_runs/insights_test.cpp) |

### tests/unit/test_interpreter.py
C++ files citing it: feat_devtools/interpreter_test.cpp

| Python test | C++ |
|---|---|
| test_basic_analysis_with_files_and_table | verified: interp_runs_code_and_returns_files (input file read, output file returned, input file not returned, result_table.csv from the last value, workdir removed by cleanup) |
| test_network_is_blocked | verified: interp_sandbox_offers_no_network_process_or_outside_file_access (fetch / XMLHttpRequest denied) + interp_profile_denies_by_default_and_allows_only_the_program_and_job_folder ("(deny network*)") |
| test_home_and_data_folder_are_not_readable | verified: interp_sandbox_offers_no_network_process_or_outside_file_access (data folder) + ported: interp_ported_home_project_and_outside_writes_blocked (~/.ssh list and key, a probe file in the data folder, this project's own file) |
| test_writes_outside_workdir_are_blocked | verified: interp_sandbox_offers_no_network_process_or_outside_file_access + ported: interp_ported_home_project_and_outside_writes_blocked (beside the job folder and /tmp) |
| test_no_subprocess_no_fork_bomb | verified: interp_sandbox_offers_no_network_process_or_outside_file_access (require("child_process") denied), interp_profile_... ("(deny process-fork)") + ported: interp_ported_no_subprocess_timeout_and_one_huge_print ("hi" never printed). No fork API exists in the JavaScript job, so the fork bomb has no counterpart |
| test_timeout_memory_and_output_caps | verified: interp_timeout_memory_output_and_disk_limits (timeout text, memory kill and text, output kill) + verified: interp_ported_no_subprocess_timeout_and_one_huge_print (fixed 2026-12-10 by builder fixes: Stream::line now writes the part of an oversized line that fits before the marker, so the server sees the output and stops the job past 64000 characters) |
| test_environment_carries_no_secrets | ported: interp_ported_environment_carries_no_secrets (a secret set in the server's environment appears nowhere in the job's output; no process / Deno / Bun / std / os / environment / require global exists) |
| test_bad_input_files_refused | verified: interp_validate_files_matches_python ("../x", "a/b", non-string content, and more) |

### tests/unit/test_knowledge.py
C++ files citing it: feat_knowledge/text_test.cpp

| Python test | C++ |
|---|---|
| test_chunking_respects_size_overlap_and_headings | already covered by chunking_respects_size_overlap_and_headings (feat_knowledge/text_test.cpp) |
| test_tokenize_and_bm25_ranking | already covered by tokenize_and_bm25_ranking (feat_knowledge/text_test.cpp) |
| test_index_and_search_all_methods | ported: knowledge_ported_index_and_search_all_methods |
| test_hybrid_fuses_both_rankings | ported: knowledge_ported_hybrid_fuses_both_rankings |
| test_bm25_only_kb_has_no_vectors_and_falls_back | ported: knowledge_ported_bm25_only_kb_has_no_vectors_and_falls_back |
| test_remove_source_and_empty_kb | ported: knowledge_ported_remove_source_and_empty_kb |

### tests/unit/test_knowledgex.py
C++ files citing it: docs/extract_test.cpp feat_knowledge/text_test.cpp

| Python test | C++ |
|---|---|
| test_fallback_rerank_prefers_phrase_and_coverage | ported: knowledgex_ported_fallback_rerank_prefers_phrase_and_coverage (feat_knowledge/knowledgex_ported_test.cpp; rerank.rerank is internal to the store, so the two candidates come from a dense first stage with fixed vectors in Python's order, then rerank "fallback") |
| test_model_rerank_through_rerank_endpoint | ported: knowledgex_ported_model_rerank_through_rerank_endpoint (scheduler asked with the model id, query and 3 texts; order b, c, a; reranker "model") + verified: rerank_through_the_provider_with_its_key_and_fallback_path (feat_providers/stream_test.cpp: /v1/rerank 404 then /rerank, body model / documents; the body's "query" field is not compared there) |
| test_model_rerank_failure_falls_back | ported: knowledgex_ported_model_rerank_failure_falls_back (failure note contains "failed", reranker "fallback"; without a manager "Unknown rerank model") |
| test_search_with_rerank_reports_before_order | ported: knowledgex_ported_search_with_rerank_reports_before_order |
| test_kb_settings_are_validated | already covered by kb_settings_are_validated (feat_knowledge/text_test.cpp) — unchanged from port-u2 |
| test_rewrite_uses_context_and_multi_query | ported: knowledgex_ported_rewrite_uses_context_and_multi_query (fake ModelManager answers the rewrite prompt; one model call; context in messages[1]; off by default: no call) |
| test_rewrite_failure_is_harmless | ported: knowledgex_ported_rewrite_failure_is_harmless |
| test_small_to_big_returns_parent_section | ported: knowledgex_ported_small_to_big_returns_parent_section |
| test_filters_by_source_type_tag_date | ported: knowledgex_ported_filters_by_source_type_tag_date (uploads through the real extraction child) |
| test_chunk_positions_pages_and_citations | ported: knowledgex_ported_chunk_positions_pages_and_citations |
| test_edits_and_disabled_chunks_survive_reindex | ported: knowledgex_ported_edits_and_disabled_chunks_survive_reindex |
| test_ivf_recall_and_auto_switch | ported: knowledgex_ported_ivf_recall_and_auto_switch (std::mt19937(1) data, not numpy's; recall 400/400) |
| test_search_uses_ivf_when_forced | ported: knowledgex_ported_search_uses_ivf_when_forced (the C++ index is private: "ivf is not None" not observable; the best chunk is compared tie-aware — the 64-bucket stand-in embedder (sha256 here, md5 in Python) gives d517 a 4-way tie) |
| test_score_run_recall_and_mrr | already covered by score_run_recall_and_mrr (feat_knowledge/text_test.cpp) — unchanged from port-u2 |
| test_pptx_text_notes_and_guards | ported: knowledgex_ported_pptx_text_notes_and_guards (Python's 2-slide deck built with docs::ZipWriter; DOCTYPE entity and 40 MiB+10 member refused "damaged") |
| test_html_readable_epub_eml_rtf_json_front_matter | ported: knowledgex_ported_html_readable_epub_eml_rtf_json_front_matter (Python's inputs; e-mail date through parse_date > 1.7e9) |
| test_audio_through_transcriber_and_missing_engine | ported: knowledgex_ported_audio_through_transcriber_and_missing_engine (KnowledgeStore::set_transcriber) |
| test_image_ocr_with_vision | verified: knowledgex_ported_image_ocr_with_vision (fixed 2026-12-10 by builder fixes: the OCR profile also allows reading the program's own folder entry, and Vision's compiled-model cache lives in a private home of the extraction scratch, CFFIXED_USER_HOME=<work>/ocr-home, read/write/issue-extension there only; the real home stays closed) |

### tests/unit/test_lanserve.py
C++ files citing it: feat_publish/conformance_test.cpp feat_publish/lan_test.cpp

| Python test | C++ |
|---|---|
| test_published_surface_passes_and_is_marked | ported: lanserve_published_surface_passes_and_is_marked (feat_publish/lanserve_ported_test.cpp; "marked lan" = LanContext, no scope key) |
| test_everything_else_is_404 | ported: lanserve_everything_else_is_404 (a NUL in the target is refused by the HTTP parser before the gate) |
| test_wrong_methods_are_404 | ported: lanserve_wrong_methods_are_404 |
| test_raw_path_must_match_the_decoded_path | ported: lanserve_raw_path_must_match_the_decoded_path (root_path / missing raw_path have no C++ counterpart) |
| test_other_scope_types_never_reach_the_app | dropped: Python-only internals (ASGI websocket / lifespan scope types; the C++ LAN router only serves HTTP requests) |
| test_host_header_validation | ported: lanserve_host_header_validation |
| test_missing_or_duplicate_host_is_refused | ported: lanserve_missing_or_duplicate_host_is_refused |
| test_names_for_all_interfaces_and_a_single_address | ported: lanserve_names_for_all_interfaces_and_a_single_address |
| test_credentials_are_sanitised | ported: lanserve_credentials_are_sanitised (through header_dropped) |
| test_openai_route_needs_a_web_key_here | ported: lanserve_openai_route_needs_a_web_key_here |
| test_body_limit_applies_before_the_app | ported: lanserve_listener_starts_stops_reports_a_busy_port_and_body_limit (C++ answers 401 to a keyless request before reading the body; with a web key an oversized body is 413) |
| test_scope_marker_cannot_come_from_a_header | dropped: Python-only internals (the ASGI scope key; the C++ LAN context is chosen by the listener object, no header is consulted) |
| test_hooks_make_a_lan_request_nobody_and_use_the_gate_host_verdict | ported: lanserve_hooks_use_the_gate_host_verdict_for_lan_requests (CoreLanGate; "nobody" = lanserve_app_a_lan_request_is_never_the_local_owner) |
| test_allow_list_text_lists_every_rule | ported: lanserve_allow_list_text_lists_every_rule (the count equals Python's list: lan_helpers_match_python) |
| test_listener_starts_stops_and_reports_a_busy_port | ported: lanserve_listener_starts_stops_reports_a_busy_port_and_body_limit |

### tests/unit/test_lanserve_app.py

| Python test | C++ |
|---|---|
| test_a_lan_request_is_never_the_local_owner | ported: lanserve_app_a_lan_request_is_never_the_local_owner |
| test_host_check_uses_the_gate_verdict_only_for_lan_requests | ported: lanserve_hooks_use_the_gate_host_verdict_for_lan_requests (CoreLanGate vs security::host_allowed) |
| test_gate_in_front_of_the_real_app | ported: lanserve_app_gate_in_front_of_the_real_app |

### tests/unit/test_license.py
C++ files citing it: buildtools/dev_license_test.cpp feat_appmgmt/license_test.cpp

| Python test | C++ |
|---|---|
| test_valid_licence_round_trip | ported: license_ported_valid_round_trip (+ license_round_trip_and_codes); feature de-duplication is the issuing tool's, not the verifier's |
| test_key_id_is_spki_sha256_prefix | verified: keys_key_id_matches_python (key ids derived in Python) |
| test_machine_code_formula | verified: license_machine_binding |
| test_error_malformed_and_too_large | ported: license_ported_malformed_and_too_large (non-string inputs 12 / None are Python typing) |
| test_error_unknown_key_bad_signature_wrong_product | ported: license_ported_unknown_key_and_product, license_round_trip_and_codes |
| test_error_time_machine_revoked | ported: license_ported_time_machine_revoked |
| test_updates_covered | ported: license_ported_updates_covered (Python None = release time 0) |
| test_canonical_form_rejections_even_with_valid_signature | ported: license_ported_canonical_variants, license_canonical_rejections_are_signed_but_refused |
| test_field_types_and_ranges | ported: license_ported_field_types_and_ranges, license_schema_rejections |
| test_signature_encoding_tricks | ported: license_ported_signature_encoding_tricks |
| test_revocation_list_is_not_a_licence_and_vice_versa | ported: license_ported_revocation_list_vs_licence |
| test_mutated_licences_are_never_accepted | verified: license_truncation_and_mutation_loop (4000 mutations, only whitespace-identical texts accepted) |
| test_only_p256_keys_load | ported: license_ported_only_p256_keys_load (P-384 and Ed25519 SPKI refused; the P-384 PEM is a hand-made point, so it is refused as not P-256 or as invalid; the C++ loader has no expected-key-id argument) |
| test_evaluate_trial_states | ported: license_ported_evaluate, state_table |
| test_evaluate_licensed_expired_invalid_seats | ported: license_ported_evaluate, state_table, state_display_fields |
| test_evaluate_clock_rollback | ported: license_ported_evaluate, state_table |
| test_build_config_sources | verified: license_key_config (override, bundled ignores it, broken file); Python's "two bad keys → 2 errors" count is not repeated |
| test_machine_uuid_uses_fixed_argv | dropped: Python ran /usr/sbin/ioreg; C++ reads IOPlatformUUID through IOKit (proc::hardware_uuid, no child process). The bundled-ignores-override rule is in LicenseService::machine_uuid, not unit-tested here |
| test_dev_tool_refuses_repo_and_issues | verified: dev_license_keygen_issue_verify_and_tamper, dev_license_refuses_the_repository_and_bad_arguments |
| test_wrappers_refuse_work_when_blocked | verified: license_before_start_refuses_when_blocked, license_before_seat_hook (C++ has one before-start / before-seat gate instead of per-class wrappers) |
| test_low_s_required_and_dev_tool_normalises | ported: license_ported_low_s_required |
| test_check_order_decides_the_code | ported: license_ported_check_order |
| test_retired_key | already covered by license_retired_key; retired-key revocation list in license_ported_check_order |
| test_updates_ended_is_a_status | already covered by license_updates_ended_is_a_status |
| test_reference_field_limits | ported: license_ported_reference_field_limits |
| test_revocation_list_limits | ported: license_ported_revocation_list_limits |
| test_evaluate_trial_seats_and_rollback_floor | ported: license_ported_evaluate |
| test_generator_output_verifies_in_python | verified: test_licensing_e2e (licensing/tests/e2e_test.cpp: generator output verified by the app verifier, bound / wrong machine, updates_ended, revocation) |
| test_python_and_reference_judge_alike | verified in part: test_licensing_e2e reference_open (Security.framework as the second implementation); the 150-text mutation corpus comparison is not repeated |
| test_python_vector_embedded_in_cpp_tests_verifies | verified: license_python_vector_verifies |

### tests/unit/test_macapp_build.py
Dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app).

| Python test | C++ |
|---|---|
| test_parse_version | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_parse_version_rejects | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_read_version_matches_package | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_info_plist_from_template | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_wheel_min_macos | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_requirement_names_and_lock | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_select_distributions_drops_dev_only | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_path_scanner_and_classification | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_is_macho | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_arguments | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_help_runs | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |
| test_swift_sources_keep_the_security_posture | dropped: tests tools/build_macapp.py (Python build tooling, deleted with the Python app) |

### tests/unit/test_mcpx.py
C++ files citing it: feat_agent/seams_test.cpp feat_mcp/units_test.cpp

| Python test | C++ |
|---|---|
| test_validate_refuses_shell_strings_and_bad_env | verified in part: validate_stdio_rules (feat_mcp/units_test.cpp) + ported: mcpx_ported_validate_refuses_shell_strings_and_bad_env (all 8 refused definitions, the accepted one keeps args) |
| test_sanitize_hidden_chars_tags_and_instructions | verified in part: sanitize_strips_hidden_text_and_flags_instructions, sanitize_schema_bounds_depth_and_descriptions + ported: mcpx_ported_sanitize_flags_and_model_description (flag names, "truncated" at MAX_DESC, the model-facing description) |
| test_pinning_withholds_changed_definitions_until_approved | verified: pins_first_use_change_withhold_approve_and_revert + ported: mcpx_ported_pins_survive_a_restart_and_name_the_tool (a new Pins on the same database still says "changed"; changed() names the tool) |
| test_collision_free_names_and_withheld_tool | verified: hub_collisions_injection_pins_and_caps (unique names of at most 64 characters, withheld changed tool and its text) + ported: mcpx_ported_collision_free_names_keep_unchanged_names ("mcp__a__x.y" and "mcp__a__x_y" kept) |
| test_stdio_lifecycle_call_restart_secret_and_shutdown | verified in part: stdio_sdk_server_lifecycle_and_scrubbed_env, stdio_env_sandbox_and_crash_restart + verified: mcpx_ported_stdio_lifecycle_through_the_hub (fixed 2026-12-10 by builder fixes: Hub::call_tool rebuilds its map when the cached client is gone, so the restarted client answers) |
| test_stdio_missing_command_backs_off_and_gives_up | verified: stdio_missing_command_backs_off_then_gives_up (status "failed", error has "was not found" and the attempt count) |
| test_tool_definition_change_after_restart_is_withheld | verified in part: stdio_rug_pull_while_running + ported: mcpx_ported_definition_change_after_restart_is_withheld (after restart(), withheld while echo stays; approve; then listed with the "instruction_like" flag) |

### tests/unit/test_mcpx_browser.py
C++ files citing it: feat_devtools/browser_test.cpp

| Python test | C++ |
|---|---|
| test_local_mode_renders_text_and_screenshot | ported: cdp browser_ported_local_mode_renders_text_and_screenshot (title "Local page", text has "Hello browser", PNG screenshot; the fake core answers every request in place of the unguarded fetch) |
| test_guarded_refuses_private_address | verified: browser_broker_refuses_every_p8_shape_in_server_mode (127.0.0.1 and 30+ other private shapes refused; the loopback listener sees no request; url_refusal refuses the address the model asked for) |
| test_only_http_schemes | verified: browser_check_url_matches_python + ported: browser_ported_only_http_schemes (the Python list: file, chrome, javascript:, ftp) |
| test_guarded_intercepts_every_subrequest | verified for the core side: browser_broker_refuses_every_p8_shape_in_server_mode, browser_broker_rechecks_every_redirect_hop (every request a page makes reaches the core as ask("fetch") and is checked; private, 10.x and file: refused, the listener never hit). Not compared: that a rendered page's image / iframe / fetch actually go through the broker, and final_url after a redirect; needs the renderer |
| test_downloads_are_not_saved | ported: cdp browser_ported_downloads_are_not_saved (an attachment response gives an error and no text; nothing is left in the helper folder) |

### tests/unit/test_media.py
Partly dropped: TTS / voice cases dropped (removed, NOPY.md); image parts belong to feat_imagegen.

| Python test | C++ |
|---|---|
| test_classify_tasks | ported: classify_ported_tasks (the 8 non-MLX parameter rows); the 5 MLX rows (mlx-community whisper x2, Kokoro, pocket-tts, Qwen3 MLX) dropped: MLX removed |
| test_embedding_flag_and_audio_and_vision_flags | ported: classify_ported_embedding_flag_and_media_task (bert embedding flag, GGUF embedding, media_task tts / image); the MLX audio and vision chat assertions dropped: MLX removed |
| test_library_scan_reports_media_tasks | dropped: all three fixture repos are MLX models (whisper MLX, pocket-tts, Qwen3 MLX) |
| test_split_sentences_and_wav | ported: media_ported_split_sentences (split part); wav_bytes dropped (TTS output, removed) |
| test_files_are_per_account_and_typed | ported: media_ported_files_are_per_account_and_typed |
| test_retention_cleanup | ported: media_ported_retention_cleanup |
| test_status_local_defaults | dropped: local MLX whisper / MLX TTS voices (the C++ status shape: test_feature_loaded_and_status in integration_suite/test_media.cpp; local STT is whisper.cpp: local_stt_runs_whisper_cli_and_tts_is_gone) |
| test_local_speech_and_transcription | speech half dropped (TTS removed); transcription half verified: transcription_is_capped_charged_and_formatted (feat_apicompat/routes_test.cpp; json / text / verbose_json / srt). Not compared: the verbose_json `language` echo ("de") |
| test_auth_is_enforced | verified: access_token_mode_guards_every_v1_handler_kind (feat_apicompat/routes_test.cpp: speech, transcriptions, embeddings answer 401 without a credential) + test_images_files_are_per_account (integration_suite/test_media.cpp: anonymous /v1/images/generations is 401) |
| test_idle_unload | already covered by test_real_model_chat_tool_api_and_idle_unload (integration_suite/test_smoke_real_model.cpp) |
| test_remote_endpoints | not verified per assertion: partly in integration_suite/test_media.cpp test_speech_transcription_embeddings_remote and test_images_files_are_per_account (remote transcription, remote speech RIFF, b64 PNG, the file URL per account). Not covered anywhere found: /api/media/status with remote models (image available, stt source "remote", "alloy" voice), `n: 2`, the file's CSP `sandbox`, `/api/media/files/..%2F..%2Fetc` 404, empty prompt 400, response_format "html" 400. The image parts belong to test_imagegen's owner |
| test_embeddings_route | verified: embeddings_shapes_and_errors (feat_apicompat/routes_test.cpp; "nope::x" 404 is the fake's "fake::missing") + ported: media_ported_embeddings_list_shape (object "list", 3-float vectors, builtin:: default) |
| test_generate_image_tool | verified: media_ported_generate_image_tool_is_registered (fixed 2026-12-10 by builder fixes: feat_apicompat install_media registers generate_image, backed by the ImageMaker of feat_imagegen; the test adds a stand-in tool registry because it links no feat_agent) |
| test_maintenance_uses_retention_setting | ported: media_ported_maintenance_uses_retention_setting |

### tests/unit/test_migration.py
C++ files citing it: feat_authx/migrate_test.cpp

| Python test | C++ |
|---|---|
| test_migration | verified: orrery_upgrade_then_python_opens_it (backup names and SQLite header, rename, models.ini keys and comments, config.json accent / theme / migrations, user_version, chat / replies / kb rows owned by "owner", idempotent second run with one backup), orrery_same_files_as_python + ported: migration_ported_backup_holds_the_original_files (models.ini and config.json byte for byte in the backup), migration_ported_agent_files_are_imported_once (the agent JSON lands in the table with name, instructions, owner_id "owner"; file renamed .json.imported; second import does nothing) |
| test_fresh_folder_needs_nothing | verified: orrery_fresh_and_ini_only |
| test_only_ini_keys_left | verified: orrery_fresh_and_ini_only |
| test_orrery_env_vars_are_honoured | verified: migration_ported_orrery_env_vars_are_honoured (fixed 2026-12-10 by builder fixes: platform::data_dir() uses ASTRALA_DATA, else ORRERY_DATA, else the default; paths_test data_dir_follows_astrala_data covers it) |

### tests/unit/test_modelinfo.py
Partly dropped: MLX model introspection cases dropped (MLX removed); GGUF cases belong to feat_providers.
C++ files citing it: feat_providers/modelinfo_test.cpp

| Python test | C++ |
|---|---|
| test_template_heuristics | verified: modelinfo_fixture_templates_match_python (all 12 fixture templates: mode, control, tools, evidence) |
| test_effort_levels_default_and_literals | ported: modelinfo_ported_template_cases |
| test_effort_wins_over_enable_thinking | ported: modelinfo_ported_template_cases |
| test_thinking_word_in_text_or_attr_is_not_a_switch | ported: modelinfo_ported_template_cases |
| test_other_think_markers_always | ported: modelinfo_ported_template_cases |
| test_empty_template_unknown_tools | verified: modelinfo_synthetic_templates_match_python, modelinfo_ported_template_cases |
| test_gguf_reader_all_types | ported: modelinfo_ported_gguf_reader_all_types |
| test_gguf_reader_max_array | ported: modelinfo_ported_gguf_reader_all_types (arrays with max_array=10; the tokenizer.ggml.tokens / .model checks are not portable: the C++ reader has no want_prefixes argument and does not return those keys) |
| test_gguf_per_layer_head_count_kv | ported: modelinfo_ported_gguf_per_layer_head_count_kv |
| test_gguf_bad_files | ported: modelinfo_ported_gguf_bad_files |
| test_from_gguf | ported: modelinfo_ported_from_gguf |
| test_gguf_without_template | ported: modelinfo_ported_from_gguf |
| test_gguf_speed_synthetic | ported: modelinfo_ported_from_gguf (200,000 tokens under 0.5 s) |
| test_real_lfm3_gguf | dropped: needs a downloaded LFM3-Omni GGUF (Python skips the test when the file is absent). The C++ tests never read the owner's models |
| test_mlx_dir_basic | dropped: MLX removed |
| test_mlx_dir_sentinel_and_jinja_file | dropped: MLX removed |
| test_mlx_dir_tokenizer_max_and_template_list | dropped: MLX removed |
| test_mlx_dir_vlm_text_config_and_json_template | dropped: MLX removed |
| test_mlx_dir_audio_and_processor | dropped: MLX removed |
| test_mlx_dir_missing_or_corrupt | dropped: MLX removed |
| test_ollama_thinking_tools | verified: modelinfo_server_metadata_matches_python (whole to_dict of the same fixture file) |
| test_ollama_gptoss_effort | verified: modelinfo_server_metadata_matches_python |
| test_ollama_plain | verified: modelinfo_server_metadata_matches_python |
| test_ollama_without_capabilities_uses_template | ported: modelinfo_ported_ollama_without_capabilities_uses_template (reads tests/fixtures/ollama_show_thinking_tools.json from the Python tree, as modelinfo_test.cpp does) |
| test_llamacpp_props | verified in part: modelinfo_server_metadata_matches_python (the fixture file); the in-test variants are not repeated |
| test_lmstudio_models | verified: modelinfo_server_metadata_matches_python |
| test_openai_models | verified in part: modelinfo_server_metadata_matches_python (fixture files); from_openai_model({"id": "z"}) not repeated |
| test_reasoning_params_none | verified: modelinfo_reasoning_params_match_python (every request word × mode from Python) |
| test_reasoning_params_toggle | verified: modelinfo_reasoning_params_match_python |
| test_reasoning_params_effort | verified: modelinfo_reasoning_params_match_python |
| test_reasoning_params_effort_clamping | verified in part: modelinfo_reasoning_params_match_python (level sets differ from the Python test's) |
| test_reasoning_params_always | verified: modelinfo_reasoning_params_match_python |
| test_estimate_context_memory | verified in part: modelinfo_clamp_and_estimate_match_python (kv_bits 4 and the n_head fallback case not repeated) |
| test_clamp_context | verified: modelinfo_clamp_and_estimate_match_python ("abc" is Python typing) |
| test_merge | ported: modelinfo_ported_merge_and_observe (merge(None) has no C++ counterpart) |
| test_merge_observed_wins | ported: modelinfo_ported_merge_and_observe |
| test_observe | ported: modelinfo_ported_merge_and_observe |
| test_info_cache | verified: modelinfo_info_cache_and_fingerprint |
| test_info_cache_corrupt | verified: modelinfo_info_cache_and_fingerprint |
| test_fingerprint_path | verified: modelinfo_info_cache_and_fingerprint |

### tests/unit/test_modelsx.py
Partly dropped: MLX-specific estimator / conversion cases dropped; the rest belongs to feat_modelsx.
C++ files citing it: jinja/helper_test.cpp feat_modelsx/golden_test.cpp feat_modelsx/template_test.cpp feat_modelsx/routes_test.cpp

| Python test | C++ |
|---|---|
| test_estimate_adds_parts_and_applies_factor | ported: modelsx_ported_estimate |
| test_estimate_unknown_arch_is_approximate_and_bounded | ported: modelsx_ported_estimate |
| test_calibration_median_and_clamp | ported: modelsx_ported_calibration |
| test_limit_budget_battery_and_verdict | ported: modelsx_ported_limit_and_verdict |
| test_auto_context | ported: modelsx_ported_auto_context_and_fit |
| test_fit_for_size_from_search_results | ported: modelsx_ported_auto_context_and_fit |
| test_gguf_parts_and_lora_paths | ported: modelsx_ported_gguf_parts_and_lora_paths |
| test_pressure_parsers | ported: modelsx_ported_pressure_and_pmset_parsers |
| test_pmset_parser | ported: modelsx_ported_pressure_and_pmset_parsers |
| test_readers_return_a_shape_on_this_machine | ported: modelsx_ported_readers_return_a_shape. read_pressure / read_power are private to register.cpp, so the test repeats them with proc::memory_pressure and parse_pmset over `pmset -g batt` |
| test_due_preloads_once_per_day_and_weekday | ported: modelsx_ported_due_preloads |
| test_settings_validation | ported: modelsx_ported_settings_validation |
| test_elo_replay | ported: modelsx_ported_elo_replay |
| test_pick_pair | ported: modelsx_ported_pick_pair (fixed-seed below()) |
| test_routing_rules | ported: modelsx_ported_routing_rules |
| test_fallback_order | ported: modelsx_ported_fallback_order |
| test_disk_report_duplicates_and_unused | ported: modelsx_ported_disk_report |
| test_scan_ollama_and_lmstudio_fake_tree | ported: modelsx_ported_scan_ollama_and_lmstudio (feat_modelsx/more_ported_test.cpp); passes since builder fixes changed is_gguf() to read only the 4-byte magic |
| test_render_template_and_sandbox | ported: modelsx_ported_render_template_and_sandbox (sandboxed C++ `template` helper; the hostile templates answer 400) |
| test_bench_prompt_sizes | ported: modelsx_ported_bench_prompt_sizes |
| test_admission_refuses_and_warns | already covered by service_admission_refuses_and_warns |
| test_estimator_drives_the_budget_two_models_fit | ported: modelsx_ported_estimator_two_models_fit |
| test_measurements_calibrate | ported: modelsx_ported_measurements_calibrate |
| test_pressure_unloads_only_idle_models | ported: modelsx_ported_pressure_unloads_only_idle_models |
| test_preload_step_loads_politely | ported: modelsx_ported_preload_step_loads |

### tests/unit/test_modelsx_convert.py
Dropped: MLX conversion is removed (MLX support removed, .scratch/NOPY.md).

| Python test | C++ |
|---|---|
| test_validate_and_estimate | dropped: MLX conversion is removed (MLX support removed, .scratch/NOPY.md) |
| test_line_parser_stages_and_percent | dropped: MLX conversion is removed (MLX support removed, .scratch/NOPY.md) |
| test_real_convert_tiny_model | dropped: MLX conversion is removed (MLX support removed, .scratch/NOPY.md) |

### tests/unit/test_netguard.py
C++ files citing it: netclient/address_test.cpp netclient/fetch_test.cpp

| Python test | C++ |
|---|---|
| test_public_addresses | already covered by public_addresses (netclient/address_test.cpp) |
| test_non_public_addresses | already covered by non_public_addresses (netclient/address_test.cpp) |
| test_is_public_ip_accepts_address_objects_and_brackets | verified in part: is_public_ip_brackets_and_zone (netclient/address_test.cpp) + ported: netguard_ported_is_public_ip_accepts_address_objects_and_brackets (the parsed-address overload: 8.8.8.8 public, 10.0.0.1 not). Python's None / int arguments have no C++ counterpart (typed parameter); "" and "2130706433" as text are refused |
| test_resolve_public_ok | already covered by resolve_public_ok (netclient/address_test.cpp) |
| test_dns_that_resolves_to_private_is_blocked | already covered by dns_that_resolves_to_private_is_blocked (netclient/address_test.cpp) |
| test_bad_or_private_hosts_never_reach_dns | already covered by bad_or_private_hosts_never_reach_dns (netclient/address_test.cpp) |
| test_unresolvable_host | already covered by unresolvable_host (netclient/address_test.cpp) |
| test_real_resolver_shape | already covered by real_resolver_shape (netclient/address_test.cpp) |
| test_fetch_pins_the_resolved_address | already covered by fetch_pins_the_resolved_address (netclient/fetch_test.cpp) |
| test_fetch_host_header_carries_non_default_port_and_ipv6 | already covered by fetch_host_header_carries_non_default_port_and_ipv6 (netclient/fetch_test.cpp) |
| test_fetch_refuses_before_any_connection | already covered by fetch_refuses_before_any_connection (netclient/fetch_test.cpp) |
| test_fetch_blocks_dns_to_private | already covered by fetch_blocks_dns_to_private (netclient/fetch_test.cpp) |
| test_redirect_to_private_or_forbidden_is_blocked | already covered by redirect_to_private_or_forbidden_is_blocked (netclient/fetch_test.cpp) |
| test_redirects_are_followed_and_rechecked | already covered by redirects_are_followed_and_rechecked (netclient/fetch_test.cpp) |
| test_redirect_limit | already covered by redirect_limit (netclient/fetch_test.cpp) |
| test_post_becomes_get_on_303 | already covered by post_becomes_get_on_303 (netclient/fetch_test.cpp) |
| test_size_cap_while_streaming | already covered by size_cap_while_streaming (netclient/fetch_test.cpp) |
| test_methods_headers_and_head | already covered by methods_headers_and_head (netclient/fetch_test.cpp) |
| test_network_errors_and_timeouts_become_blocked | already covered by network_errors_and_timeouts (netclient/fetch_test.cpp) |
| test_environment_proxies_are_ignored | already covered by environment_proxies_are_ignored (netclient/fetch_test.cpp) |

### tests/unit/test_oidc.py
C++ files citing it: crypto/jwt_test.cpp http_suite/selftest/fakes_test.cpp http_suite/kit/test_crypto.hpp http_suite/kit/mock_oidc.hpp

| Python test | C++ |
|---|---|
| test_happy_path_end_to_end | already covered by flow_happy_path_end_to_end (feat_authx/oidc_flow_test.cpp) |
| test_next_is_kept_but_only_on_site | already covered by flow_next_is_kept_but_only_on_site (feat_authx/oidc_flow_test.cpp) |
| test_returning_user_is_matched_by_subject | ported: oidc_ported_returning_user_is_matched_by_subject (feat_authx/oidc_ported_test.cpp; NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_sso_login_rotates_the_session | verified: flow_returning_user_matched_by_subject_and_session_rotates (stale cookie answers 401) |
| test_wrong_state | ported: oidc_ported_wrong_and_replayed_state (no /token call, no user) plus flow_state_checks (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_replayed_state | ported: oidc_ported_wrong_and_replayed_state (/api/me 200 after the first callback) plus flow_state_checks (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_state_is_bound_to_the_browser_that_started | verified: flow_state_checks (feat_authx/oidc_flow_test.cpp) |
| test_state_expires_after_ten_minutes | already covered by state_expires_after_ten_minutes (feat_authx/oidc_unit_test.cpp) |
| test_state_of_another_provider_is_refused | already covered by flow_state_of_another_provider_is_refused (feat_authx/oidc_flow_test.cpp) |
| test_rejections | already covered by cjson_canonical_rejections (license/cjson_test.cpp) |
| test_several_audiences_with_matching_azp_is_fine | verified: flow_id_token_rejections (last case) |
| test_unknown_kid_triggers_exactly_one_jwks_refetch | verified: unknown_kid_triggers_exactly_one_refetch (cooldown by clock instead of setting it to 0) |
| test_key_rotation_is_picked_up | verified: key_rotation_refetch_is_rate_limited_then_picked_up |
| test_discovery_issuer_must_match | verified: flow_discovery_and_secret_problems |
| test_provider_errors_are_not_reflected | already covered by flow_provider_errors_are_not_reflected (feat_authx/oidc_flow_test.cpp) |
| test_client_secret_problems | verified: flow_discovery_and_secret_problems |
| test_unreachable_provider | already covered by unreachable_provider (feat_authx/oidc_unit_test.cpp) |
| test_unknown_and_disabled_providers | verified: flow_unknown_disabled_and_rate_limited |
| test_start_is_rate_limited | verified: flow_unknown_disabled_and_rate_limited |
| test_userinfo_fallback_for_email | ported: oidc_ported_email_verification_and_trust (/userinfo call) plus flow_email_verification_rules (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_string_email_verified_is_understood | ported: oidc_ported_email_verification_and_trust ("true") plus flow_email_verification_rules ("false") (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_provider_that_does_not_report_verification | ported: oidc_ported_email_verification_and_trust (trust_email) plus flow_email_verification_rules (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_disallowed_domain | ported: oidc_ported_domain_and_tenant_details (no account written) plus flow_domain_rules (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_global_domain_allow_list_applies_to_sso_and_to_existing_links | ported: oidc_ported_domain_and_tenant_details (first refusal) plus flow_domain_rules (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_google_hosted_domain_is_enforced | verified: flow_domain_rules |
| test_disallowed_tenant | ported: oidc_ported_domain_and_tenant_details (upper-case tenant id) plus flow_tenant_rule (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_entra_multi_tenant_issuer_is_validated_per_tenant | already covered by entra_multi_tenant_issuer_is_validated_per_tenant (feat_authx/oidc_unit_test.cpp) |
| test_entra_any_tenant_only_trusts_owner_verified_domains | already covered by entra_any_tenant_only_trusts_owner_verified_domains (feat_authx/oidc_unit_test.cpp) |
| test_entra_single_tenant | verified: entra_single_tenant_upn (feat_authx/oidc_unit_test.cpp) |
| test_auto_provision_off | ported: oidc_ported_provisioning_details (nothing written) plus flow_provisioning_and_linking (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_linking_by_verified_email | ported: oidc_ported_provisioning_details (name, has_password, providers) (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_no_linking_to_unverified_local_account | verified: flow_provisioning_and_linking (identities of the squatter 0, disabled) |
| test_unverified_local_account_is_not_linked_without_auto_provision | ported: oidc_ported_provisioning_details (no identity row) plus flow_provisioning_and_linking (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_no_linking_when_the_provider_did_not_verify | verified: flow_provisioning_and_linking |
| test_disabled_account_cannot_sign_in | verified: flow_disabled_and_deleted_accounts |
| test_deleted_account_is_reprovisioned_cleanly | ported: oidc_ported_provisioning_details (exactly one identity row) plus flow_disabled_and_deleted_accounts (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_group_to_role_mapping | verified: flow_roles_from_groups (all 5 cases) |
| test_roles_follow_the_provider_on_every_sign_in | verified: flow_roles_from_groups |
| test_group_sync_never_removes_the_last_admin | verified: flow_roles_from_groups |
| test_groups_from_userinfo_custom_and_nested_claims | ported: oidc_ported_roles_details (/userinfo call, Entra roles claim) plus flow_roles_from_groups (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_admin_emails | already covered by flow_admin_emails (feat_authx/oidc_flow_test.cpp) |
| test_admin_emails_promotes_existing_account_without_role_map | ported: oidc_ported_roles_details (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_github_uses_the_verified_primary_email | ported: oidc_ported_github_and_discord_details (S256, email) plus flow_github_and_discord (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_github_without_verified_primary_email | verified: flow_github_and_discord (all 5 cases) |
| test_discord_requires_verified_email | ported: oidc_ported_github_and_discord_details (email_verified) plus flow_github_and_discord (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_form_post_callback_like_sign_in_with_apple | already covered by flow_form_post_callback_like_sign_in_with_apple (feat_authx/oidc_flow_test.cpp) |
| test_presets_are_complete | ported: oidc_ported_presets_are_complete (allowed algorithms via jws_alg_from_name) plus presets_are_complete_and_match_config (NOT RUN by this builder: the feat_authx harness starts tests/feat_authx/fake_idp.py (Python); compiled only) |
| test_mock_runs_standalone | dropped: starts tests/mock_oidc.py, a Python test helper |

### tests/unit/test_parser.py
C++ files citing it: feat_providers/parser_test.cpp

| Python test | C++ |
|---|---|
| test_tag_parser_survives_any_chunking | already covered by parser_tag_parser_survives_any_chunking (feat_providers/parser_test.cpp) |
| test_tag_parser_starts_in_think_and_xml_function_calls | verified: parser_starts_in_think_and_xml_function_calls (feat_providers/parser_test.cpp; also at chunk sizes 1 and 4) |
| test_parse_arguments | already covered by parser_parse_arguments (feat_providers/parser_test.cpp) |
| test_classify_model_files | verified in part: classify_cases, gguf_names (feat_localmodels/units_test.cpp) + ported: classify_ported_model_files_from_test_parser (cpp/tests/feat_localmodels/classify_ported_test.cpp; every line with the Python inputs, gpt2 unsupported, mlx vision, gguf_role / gguf_quant names) |

### tests/unit/test_passwords_totp.py
C++ files citing it: crypto/totp_test.cpp crypto/password_test.cpp feat_auth/units_test.cpp

| Python test | C++ |
|---|---|
| test_hash_format_and_roundtrip | already covered by password_hash_format_and_roundtrip (crypto/password_test.cpp) |
| test_salt_is_per_hash | verified: password_hash_format_and_roundtrip (crypto/password_test.cpp) |
| test_production_parameters | already covered by password_production_parameters (crypto/password_test.cpp) |
| test_verify_rejects_garbage_without_raising | verified: password_verify_rejects_garbage (same list plus C++-only stricter spellings) |
| test_unknown_account_costs_the_same_work | not verified: the Python test monkeypatches passwords._derive; no C++ hook counts derivations |
| test_needs_rehash_when_parameters_rise | verified: password_needs_rehash (weaker parameters via a fast hash instead of a monkeypatched constant) |
| test_hash_refuses_empty_and_huge | already covered by password_hash_refuses_empty_and_huge (crypto/password_test.cpp) |
| test_policy | already covered by sched_unloads_right_after_the_reply_by_default_policy (feat_providers/scheduler_test.cpp) |
| test_rfc6238_vectors | verified: totp_rfc6238_appendix_b (crypto/totp_test.cpp) |
| test_new_secret_is_base32_and_random | already covered by totp_new_secret_is_base32_and_random (crypto/totp_test.cpp) |
| test_verify_window | already covered by totp_verify_window (crypto/totp_test.cpp) |
| test_verify_input_handling | already covered by totp_verify_input_handling (crypto/totp_test.cpp) |
| test_otpauth_uri | already covered by totp_otpauth_uri (crypto/totp_test.cpp) |

### tests/unit/test_pool.py

| Python test | C++ |
|---|---|
| test_failover_skips_a_dead_backend_and_remembers_it | ported: pool_ported_failover_skips_a_dead_backend_and_remembers_it (also stream_pool_fails_over_from_a_dead_backend in stream_test.cpp) |
| test_all_backends_down_is_a_clear_error | ported: pool_ported_all_backends_down_is_a_clear_error |
| test_requests_spread_over_backends | ported: pool_ported_requests_spread_over_backends (6 concurrent requests, both backends served at least 2, concurrency 16) |

### tests/unit/test_presets.py
C++ files citing it: feat_localmodels/units_test.cpp base/ini_test.cpp

| Python test | C++ |
|---|---|
| test_presets_roundtrip_keeps_comments | already covered by presets_roundtrip_keeps_comments (feat_localmodels/units_test.cpp) |
| test_legacy_orrery_keys_are_read_as_astrala | already covered by presets_legacy_orrery_keys_are_read_as_astrala (feat_localmodels/units_test.cpp) |
| test_parse_llama_help | already covered by presets_parse_llama_help (feat_localmodels/units_test.cpp) |

### tests/unit/test_protect_build.py
Dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships).

| Python test | C++ |
|---|---|
| test_module_names | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_main_block_becomes_a_function | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_entry_points_cover_every_main_block_the_app_runs | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_stubs_are_small_valid_and_recognised | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_stack_guards_on_recursive_functions | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_scan_finds_source_bytecode_and_strays | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_runtime_tools_keep_named_workers_and_drop_dev_tools | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_esbuild_args_module_vs_classic | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_build_macapp_protect_arguments | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_protect_scan_cli | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |
| test_compile_small_package_and_fail_loudly | dropped: tests tools/protect_build.py (Python bytecode protection; no Python ships) |

### tests/unit/test_ratelimit.py
C++ files citing it: feat_auth/units_test.cpp

| Python test | C++ |
|---|---|
| test_allows_up_to_limit_then_blocks | already covered by ratelimit_allows_up_to_limit_then_blocks (feat_auth/units_test.cpp) |
| test_window_slides | already covered by ratelimit_window_slides (feat_auth/units_test.cpp) |
| test_buckets_are_independent_and_reset | already covered by ratelimit_buckets_are_independent_and_reset (feat_auth/units_test.cpp) |
| test_check_does_not_record_and_zero_limit_blocks | already covered by ratelimit_check_does_not_record_and_zero_limit_blocks (feat_auth/units_test.cpp) |
| test_old_rows_are_pruned | already covered by ratelimit_old_rows_are_pruned (feat_auth/units_test.cpp) |
| test_automatic_global_prune | already covered by ratelimit_automatic_global_prune (feat_auth/units_test.cpp) |
| test_shared_between_instances | verified: ratelimit_shared_between_instances_and_releasable (feat_auth/units_test.cpp; same four hits on two limiters over one database) |

### tests/unit/test_redact.py
C++ files citing it: feat_dataops/redact_test.cpp base/log_test.cpp

| Python test | C++ |
|---|---|
| test_masks_secret | verified: redact_positive_cases (feat_dataops/redact_test.cpp, all 27 cases) and log_redact_positive_and_negative (base/log_test.cpp) |
| test_leaves_ordinary_text | verified: redact_negative_and_idempotent (all 11 cases) |
| test_idempotent_and_non_strings | verified: redact_negative_and_idempotent (None/int pass-through is Python typing: C++ redact takes a string) |
| test_redact_obj | verified: redact_obj_ports_python_case (every assertion) |
| test_logging_filter | ported: log_ported_logging_filter (base/log_ported_test.cpp) |
| test_logging_config_adds_filter_everywhere | dropped: Python logging.config dictConfig wiring; in C++ every sink goes through log::format_line, which redacts (log_line_formats) |

### tests/unit/test_retention.py
C++ files citing it: db/history_test.cpp

| Python test | C++ |
|---|---|
| test_purge_removes_only_old_rows | already covered by purge_removes_only_old_rows (db/history_test.cpp) |
| test_purge_with_custom_days_and_uploads | verified (rows): purge_custom_days_keep_forever_and_keep_flag (db/history_test.cpp) + ported (uploads): retention_ported_purge_sweeps_old_uploads — the uploads sweep is the core's maintenance pass, not db::purge, so the test seeds a 40-day-old conversation and an old and a new upload before startup and reads the pass's "purged" report (default 28-day window instead of Python's days=1): sessions 1, uploads 1, the old file gone, the new one kept |
| test_clear_is_per_user | already covered by clear_is_per_user (db/history_test.cpp) |
| test_session_owner_never_changes | verified in part: org_fields_roundtrip_and_unknown_fields (feat_chats/units_test.cpp) + ported: retention_ported_session_owner_never_changes (mallory cannot delete; the conversation stays) |

### tests/unit/test_rules_agent.py

| Python test | C++ |
|---|---|
| test_deny_rule_refuses_in_every_mode_including_auto | ported: rules_agent_ported_deny_rule_refuses_in_every_mode_including_auto |
| test_global_deny_beats_account_allow | ported: rules_agent_ported_global_deny_beats_account_allow (also rules_deny_beats_allow_and_global_deny_beats_account_allow) |
| test_allow_rule_skips_the_prompt_in_ask_mode_but_only_for_its_owner | ported: rules_agent_ported_allow_rule_skips_the_prompt_in_ask_mode_but_only_for_its_owner |
| test_plan_mode_stays_read_only_with_an_allow_rule | ported: rules_agent_ported_plan_mode_stays_read_only_with_an_allow_rule |
| test_published_policy_is_not_widened_by_rules | ported: rules_agent_ported_published_policy_is_not_widened_by_rules. Difference: with names [run_command] and nothing preapproved, Python offered the tool and declined the call; C++ does not offer a host tool that is not preapproved to a published run (loop_test published_runs_use_the_publish_policy_as_given) and refuses it as unknown. The test accepts either refusal; the allow rule widens nothing in both |
| test_suggestion_round_trip_and_forged_rule | ported: rules_agent_ported_suggestion_round_trip_and_forged_rule |
| test_write_folder_deny_and_data_folder_still_protected | ported: rules_agent_ported_write_folder_deny, rules_agent_ported_data_folder_still_protected_under_an_allow_rule (an allow rule on the data folder's parent; a write_file into the real test data folder is refused as protected) |
| test_offline_filters_and_refuses | ported: rules_agent_ported_offline_refuses (web_fetch / web_search not offered, web_fetch refused with "offline mode", audit how=offline). Not compared: the local-vs-remote MCP tool split and the "Offline mode" system prompt line (need MCP servers in the rig) |
| test_audit_rows_for_every_action_with_redaction | ported: rules_agent_ported_audit_rows_for_every_action_with_redaction (list_directory instead of an MCP tool: tool, decision allow / how auto, api_key and nested password redacted, result_size, user_id, cwd; a declined run_command is decision deny / how deny / ok 0). Not compared: source "local" and session_id (no MCP server or stored session in the rig); also loop_test tool_call_in_auto_mode_runs_and_records |

### tests/unit/test_rules_engine.py
C++ files citing it: feat_studiotest/rules_test.cpp

| Python test | C++ |
|---|---|
| test_allowed | already covered by rules_bypass_attempts_are_not_allowed (feat_studiotest/rules_test.cpp) |
| test_bypass_attempts_are_not_allowed | already covered by rules_bypass_attempts_are_not_allowed (feat_studiotest/rules_test.cpp) |
| test_wrapper_spelled_out_in_pattern_is_ok | verified: rules_wrapper_spelled_out (feat_studiotest/rules_test.cpp) |
| test_single_quotes_keep_substitution_literal | already covered by rules_single_quotes_keep_substitution_literal (feat_studiotest/rules_test.cpp) |
| test_deny_hits_any_segment | already covered by rules_deny_hits_any_segment (feat_studiotest/rules_test.cpp) |
| test_deny_beats_allow_and_global_deny_beats_account_allow | already covered by rules_deny_beats_allow_and_global_deny_beats_account_allow (feat_studiotest/rules_test.cpp) |
| test_folder_rules | already covered by ws_runner_working_folder_rules (feat_workspace/runner_test.cpp) |
| test_other_tools_by_name_only | already covered by rules_other_tools_by_name_only (feat_studiotest/rules_test.cpp) |
| test_suggestions | already covered by rules_suggestions (feat_studiotest/rules_test.cpp) |
| test_validate | already covered by flows_pycompat_clean_and_validate (feat_flows/pycompat_test.cpp) |
| test_redaction_and_truncation | already covered by rules_redaction_and_truncation (feat_studiotest/rules_test.cpp) |

### tests/unit/test_runs.py
C++ files citing it: feat_runs/runs_test.cpp

| Python test | C++ |
|---|---|
| test_state_machine | already covered by appx_lock_state_machine (feat_appmgmt/appx_test.cpp) |
| test_run_to_done_with_tokens_result_and_replay | already covered by runs_run_to_done_with_tokens_result_and_replay (feat_runs/runs_test.cpp) |
| test_failed_run_records_error | already covered by runs_failed_run_records_error (feat_runs/runs_test.cpp) |
| test_limits_per_user_and_global_and_fairness | already covered by runs_limits_per_user_and_global_and_fairness (feat_runs/runs_test.cpp) |
| test_batch_runs_one_after_another_in_order | already covered by runs_batch_runs_one_after_another_in_order (feat_runs/runs_test.cpp) |
| test_approval_answer_wait_state_and_inbox | already covered by runs_approval_answer_wait_state_and_inbox (feat_runs/runs_test.cpp) |
| test_approval_times_out_to_deny | already covered by runs_approval_times_out_to_deny (feat_runs/runs_test.cpp) |
| test_non_interactive_run_is_refused_at_once | verified: runs_non_interactive_run_is_refused_at_once_and_unattended (feat_runs/runs_test.cpp; the approval is refused at once, "Approval for run_command refused: not interactive.", ok false; the run still finishes) |
| test_cancel_queued_and_running | already covered by runs_cancel_queued_and_running (feat_runs/runs_test.cpp) |
| test_attach_live_subscriber_gets_events | verified: runs_events_stream_live_frame_before_the_run_ends (a live subscriber over the events stream gets frames before the run ends and a final status "done"; C++ streams only stored events, so Python's unstored progress events with seq None have no separate check) |
| test_recover_after_restart | verified: runs_recover_after_restart_and_nothing_runs_twice (interrupted 2, requeued 1, the running row failed with the Interrupted text, the queued one done; the already-done row of Python's list is not in the C++ table) |
| test_retention_purges_old_runs_and_events | already covered by runs_retention_purges_old_runs_and_events (feat_runs/runs_test.cpp) |
| test_clean_spec_validation | ported: runs_ported_clean_spec_validation |
| test_batch_inputs_csv_jsonl_and_template | not verified per assertion |
| test_through_the_real_agent_loop | not verified per assertion |

### tests/unit/test_runs_schedule.py
C++ files citing it: feat_runs/schedule_test.cpp

| Python test | C++ |
|---|---|
| test_parse_ok | verified: every assertion is in parse_ok_kinds (feat_runs/schedule_test.cpp) |
| test_parse_bad | already covered by parse_bad (feat_runs/schedule_test.cpp) |
| test_interval_is_anchored_and_never_in_the_past | already covered by interval_is_anchored_and_never_in_the_past (feat_runs/schedule_test.cpp) |
| test_daily_and_weekdays | already covered by daily_and_weekdays (feat_runs/schedule_test.cpp) |
| test_dst_spring_forward_gap_runs_once_at_shifted_time | already covered by dst_spring_forward_gap_runs_once_at_shifted_time (feat_runs/schedule_test.cpp) |
| test_dst_fall_back_repeated_hour_runs_once | already covered by dst_fall_back_repeated_hour_runs_once (feat_runs/schedule_test.cpp) |
| test_cron_fields | already covered by cron_fields (feat_runs/schedule_test.cpp) |
| test_min_gap | verified: every assertion is in min_gap_values (feat_runs/schedule_test.cpp) |
| test_missed_runs_are_skipped_not_stampeded | already covered by missed_runs_are_skipped_not_stampeded (feat_runs/schedule_test.cpp) |
| test_describe | verified: every assertion is in describe_texts (feat_runs/schedule_test.cpp) |

### tests/unit/test_scheduler.py
C++ files citing it: feat_providers/scheduler_test.cpp

| Python test | C++ |
|---|---|
| test_each_request_loads_its_own_model_and_evicts_the_other | already covered by sched_each_request_loads_its_own_model_and_evicts_the_other (feat_providers/scheduler_test.cpp) |
| test_models_share_memory_only_inside_the_budget | already covered by sched_models_share_memory_only_inside_the_budget (feat_providers/scheduler_test.cpp) |
| test_single_engine_provider_never_holds_two_models_even_with_a_budget | already covered by sched_single_engine_provider_never_holds_two_models_even_with_a_budget (feat_providers/scheduler_test.cpp) |
| test_requests_for_different_models_take_turns_in_arrival_order | already covered by sched_requests_for_different_models_take_turns_in_arrival_order (feat_providers/scheduler_test.cpp) |
| test_a_waiting_model_cannot_be_starved_by_a_busy_one | already covered by sched_a_waiting_model_cannot_be_starved_by_a_busy_one (feat_providers/scheduler_test.cpp) |
| test_queue_events_report_position_and_loading | already covered by sched_queue_events_report_position_and_loading (feat_providers/scheduler_test.cpp) |
| test_concurrency_limit_per_model_and_parallel_slots | already covered by sched_concurrency_limit_per_model_and_parallel_slots (feat_providers/scheduler_test.cpp) |
| test_per_user_cap_lets_other_users_through | already covered by sched_per_user_cap_lets_other_users_through (feat_providers/scheduler_test.cpp) |
| test_queue_full_is_refused_not_buffered_forever | already covered by sched_queue_full_is_refused_not_buffered_forever (feat_providers/scheduler_test.cpp) |
| test_unloads_right_after_the_reply_by_default_policy | already covered by sched_unloads_right_after_the_reply_by_default_policy (feat_providers/scheduler_test.cpp) |
| test_never_policy_and_per_model_override | already covered by sched_never_policy_and_per_model_override (feat_providers/scheduler_test.cpp) |
| test_a_running_agent_turn_keeps_its_model_between_steps_but_not_forever | already covered by sched_a_running_agent_turn_keeps_its_model_between_steps_but_not_forever (feat_providers/scheduler_test.cpp) |
| test_hold_yields_to_a_waiting_model_after_its_time_slice | already covered by sched_hold_yields_to_a_waiting_model_after_its_time_slice (feat_providers/scheduler_test.cpp) |
| test_failed_load_leaves_nothing_in_memory_and_reports_the_error | already covered by sched_failed_load_leaves_nothing_in_memory_and_reports_the_error (feat_providers/scheduler_test.cpp) |
| test_cancelled_generation_releases_its_slot_and_the_model_still_unloads | already covered by sched_cancelled_generation_releases_its_slot_and_the_model_still_unloads (feat_providers/scheduler_test.cpp) |
| test_cancelled_while_queued_or_loading_does_not_leak | already covered by sched_cancelled_while_queued_or_loading_does_not_leak (feat_providers/scheduler_test.cpp) |
| test_explicit_unload_everything_and_one | already covered by sched_explicit_unload_everything_and_one (feat_providers/scheduler_test.cpp) |
| test_sweep_frees_memory_no_slot_accounts_for | already covered by sched_sweep_frees_memory_no_slot_accounts_for (feat_providers/scheduler_test.cpp) |
| test_llamacpp_context_change_restarts_the_server_and_keeps_serving | already covered by sched_llamacpp_context_change_restarts_the_server_and_keeps_serving (feat_providers/scheduler_test.cpp) |
| test_non_reloading_backends_get_the_context_per_request | already covered by sched_non_reloading_backends_get_the_context_per_request (feat_providers/scheduler_test.cpp) |
| test_polite_preload_never_disturbs_a_model_in_use | already covered by sched_polite_preload_never_disturbs_a_model_in_use (feat_providers/scheduler_test.cpp) |
| test_keep_alive_follows_the_unload_policy | already covered by sched_keep_alive_follows_the_unload_policy (feat_providers/scheduler_test.cpp) |
| test_status_lists_what_is_really_loaded | already covered by sched_status_lists_what_is_really_loaded (feat_providers/scheduler_test.cpp) |

### tests/unit/test_security_headers.py
Ported in cpp/tests/app/security_ported_test.cpp.

| Python test | C++ |
|---|---|
| test_nonce_is_fresh_and_urlsafe | ported: security_ported_nonce_is_fresh_and_urlsafe |
| test_csp_is_strict | ported: security_ported_csp_is_strict |
| test_csp_options_and_injection | ported: security_ported_csp_options_and_injection |
| test_apply_headers_defaults | ported: security_ported_apply_headers_defaults |
| test_apply_headers_with_nonce_https_and_framing | ported: security_ported_apply_headers_with_nonce_https_and_framing |
| test_client_ip_ignores_forwarded_headers_from_strangers | ported: security_ported_client_ip_ignores_forwarded_headers_from_strangers |
| test_client_ip_rightmost_untrusted | ported: security_ported_client_ip_rightmost_untrusted |
| test_scheme_and_host_only_from_trusted_proxy | ported: security_ported_scheme_and_host_only_from_trusted_proxy |
| test_origin_safe_methods_and_missing_origin | ported: security_ported_origin_safe_methods_and_missing_origin |
| test_origin_matching | ported: security_ported_origin_matching |
| test_origin_local_mode | ported: security_ported_origin_local_mode |
| test_host_local_mode_is_loopback_only | ported: security_ported_host_local_mode_is_loopback_only |
| test_host_server_mode | ported: security_ported_host_server_mode |
| test_templates_autoescape_everything | ported: security_ported_templates_autoescape_everything (login, invite and error pages; every assertion of the Python test except `web.env.autoescape is True`, a Python object) |
| test_templates_have_no_inline_script_or_handlers | ported: security_ported_templates_have_no_inline_script_or_handlers |
| test_html_response_sets_csp_nonce_and_no_store | ported: security_ported_html_response_sets_csp_nonce_and_no_store (a browser GET of an unknown page in local mode: fresh nonce CSP per response, no-store, DENY, nosniff, "Not found", brand accent and on-accent colours, custom logo, no HSTS over http; default logo without branding). Not compared: the 500 page over https with HSTS (needs an https request) |

### tests/unit/test_selftools.py
C++ files citing it: feat_selftools/routes_test.cpp

| Python test | C++ |
|---|---|
| test_catalogue_is_well_formed | ported: selftools_ported_catalogue_is_well_formed (feat_selftools/selftools_ported_test.cpp) + verified: catalogue_equals_python_byte_for_byte |
| test_registered_as_agent_tools_marked_like_the_ui_expects | ported: selftools_ported_registered_as_agent_tools_marked_like_the_ui_expects (the tool registry /api/tools serialises; not over HTTP) + verified: registered_agent_tools_never_reach_published_triggered_or_sub_runs (every tool) |
| test_validation | ported: selftools_ported_validation (re-check: the inherited "already covered by ws_hook_validation" was a name-suffix match to workspace hooks, wrong) |
| test_agents_create_update_topics_duplicate_delete | ported: selftools_ported_agents_create_update_topics_duplicate_delete |
| test_knowledge_tools | ported: selftools_ported_knowledge_tools |
| test_other_areas_happy_paths | ported: selftools_ported_other_areas_happy_paths (astrala_model_list, astrala_publish_status and astrala_flow_get read the providers / publish / flows packages, which this test executable does not install — providers would probe the local Ollama / LM Studio ports; there the answer "That is not available in this Astrala." is checked instead of Python's result) |
| test_chat_tools_rename_read_delete | ported: selftools_ported_chat_tools_rename_read_delete |
| test_ask_mode_asks_with_a_description_and_deny_does_nothing | ported: selftools_ported_ask_mode_asks_with_a_description_and_deny_does_nothing (the card's id is the agent loop's / a fresh one, not Python's "call_sel_1"; checked present) + verified: approval_in_ask_plan_auto_and_without_an_approver |
| test_auto_mode_runs_plain_changes_but_always_ask_still_asks | ported: selftools_ported_auto_mode_runs_plain_changes_but_always_ask_still_asks + verified: approval_in_ask_plan_auto_and_without_an_approver |
| test_limits | ported: selftools_ported_limits (re-check: the inherited "already covered by ws_routes_texts_and_import_limits" was a name-suffix match to workspace routes, wrong) + verified: mutation_limits_per_run_per_minute_and_creates_per_day |
| test_in_app_availability | verified: policy_matrix_equals_python_for_every_tool_caller_and_kind (fixtures/matrix.json, made from Python's in_app_block: prefs none / read_only, kinds chat, agent_all_tools, agent_listed, agent_other_owner, trigger, subagent — every case of this test) |
| test_settings_routes | ported: selftools_ported_settings_routes (over HTTP, local mode; re-check: the inherited "already covered by lanserve_settings_routes" was a name-suffix match to LAN settings, wrong) + verified: routes_state_prefs_admin_try_in_server_mode |
| test_create_area_in_catalogue_and_marked_like_other_changes | ported: selftools_ported_create_area_in_catalogue_and_marked_like_other_changes (the speech / 3-D tools and the voice_id check dropped: removed features) |
| test_create_validation | ported: selftools_ported_create_validation (re-check: the inherited "already covered by users_create_validation" was a name-suffix match to account creation, wrong; the speech and 3-D cases dropped: removed features) |
| test_image_generate_status_list_3d_from_gallery_and_isolation | ported: selftools_ported_image_generate_status_list_and_isolation (scripted image routes; the 3-D half dropped: removed feature; another account = the route's "not found" passed through) |
| test_video_returns_promptly_then_status_and_cancel | ported: selftools_ported_video_returns_promptly_then_status_and_cancel (scripted video routes; returns within kQuickWait (4 s, a constant) + 2 s instead of Python's patched 0.3 s) |
| test_speech_and_music | ported: selftools_ported_music (the speech half dropped: removed feature; scripted audio routes) |
| test_per_account_job_cap_refuses_through_tool_and_route | ported: selftools_ported_per_account_job_cap_refuses_through_tool_and_route (image / video / music; the route's 429 text returned word for word, audit "error"; the cap itself: route tests above; 3-D and speech cases dropped) |
| test_daily_quotas_refuse_through_tool_and_route | ported: selftools_ported_daily_quotas_refuse_through_tool_and_route (route's 429 text passed through; the quota itself: g5_daily_quota_survives_deleting_images, storage_cap_round6_x8_and_quota) |
| test_generation_asks_in_ask_mode_and_deny_starts_nothing | ported: selftools_ported_generation_asks_in_ask_mode_and_deny_starts_nothing |

### tests/unit/test_sessions.py
C++ files citing it: feat_auth/units_test.cpp

| Python test | C++ |
|---|---|
| test_create_stores_only_the_hash | already covered by sessions_create_stores_only_the_hash (feat_auth/units_test.cpp) |
| test_every_session_is_unique | already covered by sessions_every_session_is_unique (feat_auth/units_test.cpp) |
| test_unknown_and_malformed_tokens | already covered by sessions_unknown_and_malformed_tokens (feat_auth/units_test.cpp) |
| test_idle_expiry | already covered by sessions_idle_expiry (feat_auth/units_test.cpp) |
| test_absolute_expiry_despite_activity | already covered by sessions_absolute_expiry_despite_activity (feat_auth/units_test.cpp) |
| test_last_seen_touched_at_most_once_a_minute | already covered by sessions_last_seen_touched_at_most_once_a_minute (feat_auth/units_test.cpp) |
| test_revoke_and_revoke_all | already covered by sessions_revoke_and_revoke_all (feat_auth/units_test.cpp) |
| test_purge_expired | already covered by sessions_purge_expired (feat_auth/units_test.cpp) |
| test_listing_hides_secrets_and_caps_sessions | already covered by sessions_listing_hides_secrets_and_caps_sessions (feat_auth/units_test.cpp) |
| test_passive_requests_do_not_extend_the_idle_timeout | already covered by sessions_passive_requests_do_not_extend_the_idle_timeout (feat_auth/units_test.cpp) |

### tests/unit/test_store_uploads.py
C++ files citing it: media/sniff_test.cpp

| Python test | C++ |
|---|---|
| test_real_png_is_saved_once | ported: store_uploads_ported_real_png_is_saved_once |
| test_label_does_not_decide_the_type | ported: store_uploads_ported_label_does_not_decide_the_type |
| test_non_images_are_refused | verified in part: sniff_store_refuses_non_images (media/sniff_test.cpp, the sniffer alone) + ported: store_uploads_ported_non_images_are_refused (all 6 parameters through save_data_url; nothing written) |
| test_other_urls_are_refused | ported: store_uploads_ported_other_urls_are_refused (Python's None has no C++ counterpart) |
| test_oversized_data_is_refused | ported: store_uploads_ported_oversized_data_is_refused |

### tests/unit/test_studiotest.py
C++ files citing it: feat_agent/seams_test.cpp feat_studiotest/guardrails_test.cpp feat_studiotest/guard_test.cpp feat_studiotest/studiotest_test.cpp

| Python test | C++ |
|---|---|
| test_deterministic_evaluators | ported: studiotest_ported_deterministic_evaluators |
| test_bad_expectations_are_refused | ported: studiotest_ported_bad_expectations_are_refused |
| test_regex_evaluator_is_safe_on_hostile_reply | ported: studiotest_ported_hostile_regex_and_judge |
| test_judge_is_labelled_and_not_decided_here | ported: studiotest_ported_hostile_regex_and_judge |
| test_trace_collects_steps | ported: studiotest_ported_trace_collects_steps |
| test_run_case_with_judge_and_multiple_turns | ported: studiotest_ported_run_case_two_turns_and_judge |
| test_run_case_survives_a_broken_turn_and_errors_fail | ported: studiotest_ported_run_case_broken_turn_and_errors |
| test_diff_runs | ported: studiotest_ported_diff_runs |
| test_case_from_transcript_and_suite_import_export | ported: studiotest_ported_case_from_transcript_and_suite_import_export |
| test_templates_are_complete_and_valid | ported: studiotest_ported_templates_are_complete_and_valid. The agent fields are checked on each template as shipped, not after studio.normalize (normalize_agent needs the agent feature's normalizers). The templates are read from astrala/agent_templates, which is in the Python tree |
| test_solution_masks_secrets_and_round_trips | ported: studiotest_ported_solution_masks_secrets_and_round_trips |
| test_env_values | ported: studiotest_ported_env_values |
| test_env_names_and_substitution | ported: studiotest_ported_env_names_and_substitution |
| test_scan_gaps | ported: studiotest_ported_scan_gaps |
| test_input_block_never_reaches_the_model | ported: studiotest_ported_input_block_never_reaches_the_model (real agent loop over HTTP, chat channel; Python's web-key channel "k1" is not repeated) |
| test_input_redaction_reaches_the_model_redacted | ported: studiotest_ported_input_redaction_reaches_the_model_redacted |
| test_moderation_blocks_and_fails_closed | ported: studiotest_ported_moderation_blocks_and_fails_closed |
| test_reply_checks_happen_before_the_transcript | ported: studiotest_ported_reply_checks_happen_before_the_transcript |
| test_tool_injection_is_flagged_and_unconfigured_agents_untouched | ported: studiotest_ported_tool_injection_flagged_wrapped_and_others_untouched (a "lookup" tool registered on the real loop) |
| test_traced_turns_and_test_runs_stay_out_of_metrics | ported in part: studiotest_ported_traced_turns_stay_out_of_the_stored_chats. It runs a suite in the draft run's dev environment and checks: {{env.COMPANY}} substitution, the approval denied with nobody there to answer (the model sees no tool data), the tool check passes, and no chat is stored. Not repeated: the trace's arguments / duration / tokens.total / model fields, and the replies table (the metrics feature is not in this test binary) |
| test_judge_uses_the_model | ported: studiotest_ported_judge_uses_the_model (through a suite run with a judge expectation) |
| test_retrieved_injection_is_wrapped_in_place | ported: studiotest_ported_retrieved_injection_is_wrapped_in_place |
| test_reasoning_gets_the_content_rules_and_a_split_phrase_is_never_partly_released | already covered by guard_reasoning_gets_the_content_rules_and_a_split_phrase_is_never_partly_released |
| test_reasoning_is_redacted_and_released_before_the_reply_it_led_to | already covered by guard_reasoning_is_redacted_and_released_before_the_reply_it_led_to |
| test_what_a_subagent_says_and_thinks_gets_the_content_rules | already covered by guard_what_a_subagent_says_and_thinks_gets_the_content_rules |
| test_a_flow_variable_in_the_trace_gets_the_content_rules | already covered by guard_a_flow_variable_in_the_trace_gets_the_content_rules |
| test_side_text_passes_untouched_when_no_output_rule_is_on | already covered by guard_side_text_passes_untouched_when_no_output_rule_is_on |
| test_side_text_skips_the_reply_shape_rules | already covered by guard_side_text_skips_the_reply_shape_rules |
| test_tool_injection_is_wrapped_for_the_model_with_the_seam | ported: studiotest_ported_tool_injection_flagged_wrapped_and_others_untouched (the C++ loop has the post_tool replacement seam; the tool message the model sees starts with <untrusted_content) |

### tests/unit/test_threed.py
Dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md).

| Python test | C++ |
|---|---|
| test_classify_3d | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_classify_leaves_other_models_alone | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_request_validation | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_request_limits_and_kinds | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_job_runs_stores_and_process_exits | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_cancel_running_kills_engine | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_engine_failure_reported | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_not_set_up_quota_and_pending | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_pending_limit | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_text_to_3d_chains_image_generation | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_retention | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_child_env_and_args | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |
| test_feature_policy | dropped: 3-D generation is removed until a C++ engine exists (.scratch/NOPY.md) |

### tests/unit/test_tlsredirect.py
C++ files citing it: tls/redirect_test.cpp

| Python test | C++ |
|---|---|
| test_redirects_to_the_public_url_and_keeps_the_path | verified: redirect_to_public_url_keeps_path (tls/redirect_test.cpp) |
| test_without_a_public_url_the_host_header_is_used_only_when_plain | verified: redirect_host_header_only_when_plain |
| test_odd_targets_go_to_the_root | verified: redirect_odd_targets_go_to_root (all six targets) |
| test_header_injection_is_impossible | verified: redirect_header_injection_impossible |
| test_garbage_and_slow_clients_get_400 | already covered by redirect_garbage_and_slow_clients_get_400 (tls/redirect_test.cpp) |
| test_https_port_443_is_left_out | verified: redirect_https_port_443_left_out |
| test_a_bare_line_feed_never_reaches_the_location_header | ported: redirect_ported_a_bare_line_feed_never_reaches_the_location_header and redirect_ported_port_suffix_must_be_digits (tls/redirect_ported_test.cpp); both pass since builder fixes made https_base check the host as given and the port suffix |

### tests/unit/test_topics.py
Ported in cpp/tests/feat_agent/topics_ported_test.cpp.

| Python test | C++ |
|---|---|
| test_triggers_any_case_and_order | ported: topics_ported_triggers_any_case_and_order |
| test_regex_and_disabled | ported: topics_ported_regex_and_disabled |
| test_render | ported: topics_ported_render |

### tests/unit/test_users.py
C++ files citing it: feat_auth/units_test.cpp

| Python test | C++ |
|---|---|
| test_schema_is_idempotent_and_complete | already covered by schema_is_idempotent_and_complete (feat_auth/units_test.cpp) |
| test_owner_row | ported: users_ported_owner_row (feat_auth/users_ported_test.cpp) |
| test_create_normalises_email_and_hides_secrets | already covered by users_create_normalises_email_and_hides_secrets (feat_auth/units_test.cpp) |
| test_invalid_emails | already covered by users_invalid_emails (feat_auth/units_test.cpp) |
| test_create_validation | already covered by users_create_validation (feat_auth/units_test.cpp) |
| test_domain_allow_list_and_admin_emails | already covered by users_domain_allow_list_and_admin_emails (feat_auth/units_test.cpp) |
| test_list_paging_and_search | already covered by users_list_paging_and_search (feat_auth/units_test.cpp) |
| test_update_fields | ported: users_ported_update_fields (feat_auth/users_ported_test.cpp) |
| test_disable_ends_sessions | ported: users_ported_disable_ends_sessions (feat_auth/users_ported_test.cpp) |
| test_last_admin_is_protected | already covered by users_last_admin_is_protected (feat_auth/units_test.cpp) |
| test_delete_removes_sign_in_material | already covered by users_delete_removes_sign_in_material (feat_auth/units_test.cpp) |
| test_set_password_policy_and_rehash | already covered by users_set_password_policy_and_rehash (feat_auth/units_test.cpp) |
| test_failure_counter_lock_and_reset | already covered by users_failure_counter_lock_and_reset (feat_auth/units_test.cpp) |
| test_admin_reset_password | already covered by users_admin_reset_password (feat_auth/units_test.cpp) |
| test_invitation_flow | already covered by routes_invitation_flow (feat_authx/routes_test.cpp) |
| test_invitation_rules | ported: users_ported_invitation_rules (feat_auth/users_ported_test.cpp) |
| test_closed_registration_refuses_invitations_but_not_resets | ported: users_ported_closed_registration_refuses_invitations_but_not_resets (feat_auth/users_ported_test.cpp) |
| test_api_keys | already covered by users_api_keys (feat_auth/units_test.cpp) |
| test_api_key_expiry_disabled_owner_and_cap | ported: users_ported_api_key_expiry_disabled_owner_and_cap (cap reached with kMaxApiKeys keys instead of monkeypatching it to 2) |
| test_settings | already covered by golden_settings (feat_modelsx/golden_test.cpp) |
| test_claim_owner | ported: users_ported_claim_owner (feat_auth/users_ported_test.cpp) |
| test_claim_owner_refuses_address_of_another_account | ported: users_ported_claim_owner_refuses_address_of_another_account (feat_auth/users_ported_test.cpp) |

### tests/unit/test_vault.py
C++ files citing it: feat_actions/vault_test.cpp

| Python test | C++ |
|---|---|
| test_round_trip_and_ciphertext_at_rest | ported: vault_ported_round_trip_and_ciphertext_at_rest (feat_actions/vault_ported_test.cpp) |
| test_wrong_key_and_tamper_refused | ported: vault_ported_wrong_key_and_tamper_refused (feat_actions/vault_ported_test.cpp) |
| test_short_key_file_refused | ported: vault_ported_short_key_file_refused (feat_actions/vault_ported_test.cpp) |
| test_listing_repr_and_audit_never_show_value | ported: vault_ported_listing_and_audit_never_show_value (repr/str/pickle/caplog are Python object protocol: describe() checked instead) |
| test_rotate_delete_and_isolation | ported: vault_ported_rotate_delete_and_isolation (feat_actions/vault_ported_test.cpp) |
| test_bad_names_refused | ported: vault_ported_bad_names_refused (feat_actions/vault_ported_test.cpp) |
| test_bad_values_refused | ported: vault_ported_bad_values_refused (feat_actions/vault_ported_test.cpp) |
| test_refs_and_mask | ported: vault_ported_refs_and_mask (feat_actions/vault_ported_test.cpp) |

### tests/unit/test_videogen.py
C++ files citing it: media/webm_glb_test.cpp

| Python test | C++ |
|---|---|
| test_classify | ported (deliberate difference: city96/Wan2.1-I2V-14B-480P-gguf is runnable): videogen_ported_classify_table. C++ added a tested Wan 2.1 I2V 14B recipe after the Python test; Python said "unsupported" |
| test_ltx25_recipe | ported: videogen_ported_ltx25_recipe |
| test_classify_leaves_others_alone | ported: videogen_ported_classify_leaves_others_alone |
| test_local_models_resolve_companions | ported: videogen_ported_local_models_resolve_companions |
| test_bundle_status | ported: videogen_ported_bundle_status. "All Wan bundles installed" is checked for Python's two Wan families; the A14B / 14B families C++ added are not in the test library |
| test_request_validation | ported: videogen_ported_request_validation |
| test_request_rounding_and_defaults | ported: videogen_ported_request_rounding_and_defaults |
| test_sdcpp_args | ported: videogen_ported_sdcpp_args (real tiny GGUF and safetensors files, because the C++ argv builder safety-checks every path) |
| test_webm_info_and_poster | ported: videogen_ported_webm_info_and_poster (feat_imagegen/finalize_ported_test.cpp) |
| test_job_runs_stores_per_user_and_frees_memory | ported: videogen_ported_job_runs_stores_per_user. Not repeated: frames == 5 / percent 0 at submit (the fake's own clip), unloading the chat model, the heavy("video") lock, and usage output_tokens 5000 |
| test_one_job_per_account_cancel_and_quota | ported: videogen_ported_one_job_per_account_and_cancel; the quota after deleting is in g5_daily_quota_survives_deleting_images |
| test_errors_no_model_and_no_i2v | ported: videogen_ported_errors_no_model_and_no_i2v |
| test_retention_purges_rows_and_files | ported: videogen_ported_retention_purges_rows_and_files |
| test_process_exits_after_job_on_cancel_and_on_error | ported: videogen_ported_process_exits_after_job_on_cancel_and_on_error (finalize_ported_test.cpp; TI2V with a first frame, fake sd-cli) |
| test_child_env_has_no_secrets | ported: generation_ported_child_env_has_no_secrets |
| test_feature_policy | ported: in imagegen_ported_feature_policy_and_hook (finalize_ported_test.cpp, videogen policy rows and video/webm mime) |
| test_unsafe_weights_refused | ported: videogen_ported_unsafe_weights_refused |
| test_avi_to_webm_and_wav | ported: videogen_ported_avi_to_webm_and_wav (finalize_ported_test.cpp; an MJPEG AVI built with media::encode_jpeg) |

### tests/unit/test_workspace.py
C++ files citing it: feat_workspace/engine_test.cpp feat_workspace/compat_test.cpp

| Python test | C++ |
|---|---|
| test_project_crud_and_isolation | already covered by ws_project_crud_and_isolation (feat_workspace/engine_test.cpp) |
| test_validate_cwd | already covered by ws_validate_cwd (feat_workspace/engine_test.cpp) |
| test_secrets_are_refused | already covered by ws_secrets_are_refused (feat_workspace/engine_test.cpp) |
| test_ordinary_facts_pass | verified: ws_secrets_are_refused (feat_workspace/engine_test.cpp; its second loop has the same 4 facts) |
| test_memory_scopes_limits_search_and_dedupe | already covered by ws_memory_scopes_limits_search_and_dedupe (feat_workspace/engine_test.cpp) |
| test_digest_budget | already covered by ws_digest_budget (feat_workspace/engine_test.cpp) |
| test_prefs | already covered by ws_prefs (feat_workspace/engine_test.cpp) |
| test_front_matter_and_skill_parsing | already covered by ws_front_matter_and_skill_parsing (feat_workspace/engine_test.cpp) |
| test_skill_storage_precedence_and_folder | already covered by ws_skill_storage_precedence_and_folder (feat_workspace/engine_test.cpp) |
| test_skill_zip_import | already covered by ws_skill_zip_import (feat_workspace/engine_test.cpp) |
| test_command_templating | already covered by ws_command_templating (feat_workspace/engine_test.cpp) |
| test_command_validation_storage_and_folder | already covered by ws_command_validation_storage_and_folder (feat_workspace/engine_test.cpp) |
| test_hook_validation | already covered by ws_hook_validation (feat_workspace/engine_test.cpp) |
| test_hooks_block_pass_timeout_and_audit | already covered by ws_hooks_block_pass_timeout_and_audit (feat_workspace/engine_test.cpp) |
| test_shell_hook_only_when_chosen | already covered by ws_shell_hook_only_when_chosen (feat_workspace/engine_test.cpp) |
| test_feature_tools_prompt_and_project | verified in part: ws_agent_seams_registered, ws_agent_prompt_memory_and_skills, ws_agent_memory_tools (feat_workspace/agent_test.cpp: the 5 tools, prompt "# Project: ...", skills listed, chat remembered for the project, memory_save approval off with auto_memory, "Not saved" for a secret, search and delete scoped to the account, load_skill text and "No skill", memory off, published and unattended runs get nothing). Not compared: memory_save / memory_delete needs_approval flags at registration, the "(project) ..." search line, and project_knowledge unavailable without knowledge bases |
| test_feature_hooks_skip_published_runs | verified: ws_agent_hook_adapters (a denying pre_tool hook returns its message, a published conversation runs no hook, arguments are redacted before a hook sees them) |
| test_feature_without_seams | dropped: Python-only internals (an agent object without prompt_parts / hooks attributes; the C++ agent always offers the seams, reported by /api/workspace/status, checked in ws_agent_seams_registered) |

### tests/unit/test_workspace_agent.py
C++ files citing it: feat_workspace/agent_test.cpp

| Python test | C++ |
|---|---|
| test_system_prompt_has_project_memory_and_skills | verified in part: ws_agent_prompt_memory_and_skills (project text, project and personal memory, another account's memory left out, skills, chat remembered for the project). Not compared: AGENTS.md rules in the real system prompt (agent loop, outside feat_workspace) |
| test_memory_save_asks_unless_auto_memory | verified: ws_agent_memory_tools (needs approval with auto_memory off, not with it on, "Saved to personal memory"). Not compared: bob still asked while alice has auto_memory on |
| test_pre_tool_hook_blocks_and_post_tool_runs | verified in part: ws_agent_hook_adapters (matcher, deny message, post_tool runs, four hook audit rows). Not compared: the real loop's "Blocked by a hook: exit code 1" tool result and the interleaved audit order with the tool rows |
| test_session_hooks_run_around_a_turn | verified in part: ws_agent_hook_adapters (session_start and session_stop each run once; sub-agents do not fire them). Not compared: around a real agent turn |

## tests/ui

### tests/ui/test_ui_actions.py

| Python test | C++ |
|---|---|
| test_settings_and_studio_tab | ported: ui_actions_test_settings_and_studio_tab_1280_light, _390_dark |

### tests/ui/test_ui_admin.py

| Python test | C++ |
|---|---|
| test_admin_manages_invitations_roles_quotas_and_disabling | ported: ui_admin__admin_manages_invitations_roles_quotas_and_disabling |
| test_ordinary_user_has_no_admin_access | ported: ui_admin__ordinary_user_has_no_admin_access |
| test_account_section_enrols_totp_and_changes_password | ported: ui_admin__account_section_enrols_totp_and_changes_password (codes from astrala::crypto::totp_code_at) |
| test_admin_and_account_render_without_console_errors | ported: ui_admin__admin_and_account_render_without_console_errors_1280, _390 |
| test_local_mode_explains_and_does_not_call_the_admin_api | ported: ui_admin__local_mode_explains_and_does_not_call_the_admin_api |

### tests/ui/test_ui_agent_entry.py

| Python test | C++ |
|---|---|
| test_docked_panel_map_details_views_and_resize | ported: ui_agent_entry__docked_panel_map_details_views_and_resize |
| test_phone_sheet_dark | ported: ui_agent_entry__phone_sheet_dark |
| test_role_user_sees_talk_only | ported: ui_agent_entry__role_user_sees_talk_only (signs in through the login form, not an API request in the context) |
| test_stored_conversation_with_live_activity | ported: ui_agent_entry__stored_conversation_with_live_activity |

### tests/ui/test_ui_api.py

| Python test | C++ |
|---|---|
| test_create_key_use_it_and_see_it_in_the_log | ported: ui_suite/small_pages_test.cpp test_create_key_use_it_and_see_it_in_the_log |
| test_every_tab_renders | ported: ui_suite/small_pages_test.cpp test_every_tab_renders_390_844_dark, test_every_tab_renders_1280_800_dark |

### tests/ui/test_ui_appupdate.py

| Python test | C++ |
|---|---|
| test_section_check_and_offer | ported: ui_appupdate__section_check_and_offer_1280_light, _390_dark (feed: kit/fake_feeds.hpp FakeFeed) |
| test_feed_html_is_inert | ported: ui_appupdate__feed_html_is_inert |
| test_dot_skip_and_critical | ported: ui_appupdate__dot_skip_and_critical |
| test_not_set_up | ported: ui_appupdate__not_set_up |

### tests/ui/test_ui_appx.py

| Python test | C++ |
|---|---|
| test_rail_more_sheet_without_overflow | ported: ui_appx__rail_more_sheet_without_overflow_1280x800, _1280x560, _390x844 |
| test_customize_pin_persists | ported: ui_appx__customize_pin_persists |
| test_theme_presets_and_custom_accent | ported: ui_appx__theme_presets_and_custom_accent |
| test_language_switch_and_rtl | ported: ui_appx__language_switch_and_rtl (the chat rail entry is now "Code" in static/: the Arabic label is compared with static/locales/ar.json nav.chat instead of the Arabic for "Chat") |
| test_tour_keyboard_and_dismissal | ported: ui_appx__tour_keyboard_and_dismissal |
| test_splash_variants_skip_and_reduced_motion | ported: ui_appx__splash_variants_skip_and_reduced_motion |
| test_service_worker_and_offline_page | ported: ui_appx__service_worker_and_offline_page |

### tests/ui/test_ui_chat.py

| Python test | C++ |
|---|---|
| test_edit_creates_a_branch_that_survives_reload | ported: ui_chat__edit_creates_a_branch_that_survives_reload |
| test_sidebar_pin_folder_tags_archive_and_filters | ported: ui_chat__sidebar_pin_folder_tags_archive_and_filters |
| test_temporary_chat_is_not_stored | ported: ui_chat__temporary_chat_is_not_stored (PUT requests seen through a fetch() wrapper added before the page's scripts) |
| test_stop_then_continue_appends_to_the_same_reply | ported: ui_chat__stop_then_continue_appends_to_the_same_reply |
| test_advanced_options_reach_the_backend | ported: ui_chat__advanced_options_reach_the_backend |
| test_attached_csv_reaches_the_prompt | ported: ui_chat__attached_csv_reaches_the_prompt (prompt read from the kit fake's recorded `_user_text` / `_system`) |
| test_code_preview_button_and_share_html | ported: ui_chat__code_preview_button_and_share_html |
| test_media_controls_voice_read_aloud_and_image | ported: ui_chat__media_controls_voice_read_aloud_and_image (voice input and /image; the "Read aloud" assertion dropped: TTS removed with MLX speech) |
| test_no_console_errors | ported: ui_chat__no_console_errors_1440, ui_chat__no_console_errors_390 |

### tests/ui/test_ui_chat_audio.py

| Python test | C++ |
|---|---|
| test_attach_wav_send_player_and_reply | ported: ui_chat_audio_test_attach_wav_send_player_and_reply_1280_light, _390_dark (kit fake_openai BODIES) |
| test_recorder_with_fake_stream_attach_cancel_and_cap | ported: ui_chat_audio_test_recorder_with_fake_stream_attach_cancel_and_cap |

### tests/ui/test_ui_chat_commands.py

| Python test | C++ |
|---|---|
| test_custom_command_in_slash_menu_and_sent | ported: ui_suite/small_pages_test.cpp test_custom_command_in_slash_menu_and_sent |

### tests/ui/test_ui_chatx.py

| Python test | C++ |
|---|---|
| test_canvas_sandbox_and_renderers | ported: ui_chatx__canvas_sandbox_and_renderers_1280_light, _390_dark (host page: chatx_host.html written into /static/offline.html, which keeps the Astrala origin and the server's CSP, HOST_JS run through DevTools with dynamic imports; the sandboxed frame is read through Page.createIsolatedWorld, with Chrome started with --disable-features=IsolateSandboxedIframes for this test only so the frame stays in the page's DevTools target) |
| test_prompt_library_from_host | ported: ui_chatx__prompt_library_from_host |
| test_compare_and_council | ported: ui_chatx__compare_and_council_1280_light, _390_dark |
| test_prompt_variable_parsing | ported: ui_chatx__prompt_variable_parsing |

### tests/ui/test_ui_code.py

| Python test | C++ |
|---|---|
| test_code_page_folder_picker_and_cwd | ported: ui_code_test_code_page_folder_picker_and_cwd_1280_light, _390_dark (request bodies recorded by a fetch wrapper installed before the page's scripts; a 403 of the picker's first browse of "" is ignored: the kit puts HOME inside the protected data folder, and in the full-suite run that request was not superseded in time) |
| test_embed_agent_chat_and_release | ported: ui_code_test_embed_agent_chat_and_release |
| test_server_mode_user_has_no_code_and_talks_to_shared_agent | ported: ui_code_test_server_mode_user_has_no_code_and_talks_to_shared_agent (admin + one builder + one user; the browser signs in through the login form) |

### tests/ui/test_ui_create.py

| Python test | C++ |
|---|---|
| test_generate_view_reuse_delete | ported: ui_create_test_generate_view_reuse_delete_1280_light, _390_dark (the "Text to speech" tab assertion dropped: TTS removed) |
| test_setup_card_when_nothing_is_ready | ported: ui_create_test_setup_card_when_nothing_is_ready |
| test_model_picker_groups_families | ported: ui_create_test_model_picker_groups_families |

### tests/ui/test_ui_create_audio.py

| Python test | C++ |
|---|---|
| test_audio_tab | ported: ui_create_audio_test_audio_tab_1280_light, _390_dark (music only: song with lyrics + delete; speech and voice parts dropped, TTS / voice cloning removed). The tag chips are acestep.cpp's ([Chorus]); the item is a "song" as in Python (the first port checked "music"). Passes since the select() import was fixed in static/js/pages/create/audio.js |

### tests/ui/test_ui_create_threed.py

| Python test | C++ |
|---|---|
| test_make_view_download_delete | dropped: 3-D generation removed (NOPY.md); the page must not offer it |
| test_setup_card_for_admin | dropped: 3-D generation removed (NOPY.md); the page must not offer it |

### tests/ui/test_ui_create_video.py

| Python test | C++ |
|---|---|
| test_generate_play_first_frame_delete | ported: ui_create_video_test_generate_play_first_frame_delete_1280_light, _390_dark (first frame drawn by the page's canvas) |
| test_setup_card_when_nothing_is_ready | ported: ui_create_video_test_setup_card_when_nothing_is_ready |

### tests/ui/test_ui_dataops.py

| Python test | C++ |
|---|---|
| test_backup_section | ported: ui_suite/small_pages_test.cpp test_backup_section_1280_light, test_backup_section_390_dark |

### tests/ui/test_ui_engines.py

| Python test | C++ |
|---|---|
| test_section_renders | dropped: lists Python packages (mlx, fastapi) and their licences; the no-Python app has a different list (re-port once the engines builder's page settles) |
| test_check_install_and_restart | dropped: pip install into a Python venv with a fake package index (no Python packages) |

### tests/ui/test_ui_flows.py

| Python test | C++ |
|---|---|
| test_build_save_reload_and_run_a_flow | ported: ui_flows_test_build_save_reload_and_run_a_flow (deliberate: the agent page has no "Chat" button any more, so the flow runs in the agent's chat mounted with embedAgentChat; the docked "Test your agent" panel is closed first because it narrows the canvas; the drag uses Input.dispatchMouseEvent) |
| test_phone_width_uses_list_and_form | ported: ui_flows_test_phone_width_uses_list_and_form_light, _dark |

### tests/ui/test_ui_idle.py

| Python test | C++ |
|---|---|
| test_idle_notice_then_sign_out | ported: ui_suite/small_pages_test.cpp test_idle_notice_then_sign_out |

### tests/ui/test_ui_insights.py

| Python test | C++ |
|---|---|
| test_insights_tabs_with_data | ported: ui_suite/insights_test.cpp (4 cases) |
| test_insights_tabs_without_data | ported: ui_suite/insights_test.cpp (2 cases) |
| test_alert_banner_and_alert_form | ported: ui_suite/insights_test.cpp test_alert_banner_and_alert_form |

### tests/ui/test_ui_knowledgex.py

| Python test | C++ |
|---|---|
| test_knowledgex_tab | ported: ui_suite/pages2_test.cpp test_knowledgex_tab_1280_light, _390_dark |

### tests/ui/test_ui_lanserve.py

| Python test | C++ |
|---|---|
| test_lanserve_section_switches_the_listener | ported: ui_suite/pages2_test.cpp test_lanserve_section_switches_the_listener_1280, _390 |

### tests/ui/test_ui_license.py

| Python test | C++ |
|---|---|
| test_section_install_and_remove | ported: ui_license_test_section_install_and_remove_1280_light, _390_dark (licences signed with the crypto library, P-256 low-S, as tools/dev_license.py did) |
| test_source_build_says_not_enforced | ported: ui_license_test_source_build_says_not_enforced |

### tests/ui/test_ui_mcpx.py

| Python test | C++ |
|---|---|
| test_mcpx_section | ported: ui_mcpx_test_mcpx_section_1280, _390 (the C++ fake of cpp/tests/feat_mcp/fixtures/fake_stdio.cpp; its log line is "fake stdio server starting") |

### tests/ui/test_ui_media.py

| Python test | C++ |
|---|---|
| test_media_module_settings_and_models | ported: ui_media_test_media_module_settings_and_models_1280, _390 (the read-aloud / m.speak part dropped: TTS removed, the server answers /v1/audio/speech with 503 "TTS has no setting"; the pocket-tts Models-page branch dropped with MLX speech) |

### tests/ui/test_ui_modelsx.py

| Python test | C++ |
|---|---|
| test_tabs_render | ported: ui_modelsx_test_tabs_render_1280_light, _1280_dark, _390_light, _390_dark; pass since the MLX "Convert" part of static/js/settings/modelsx.js (GET /api/modelsx/convert) was removed |
| test_fit_calculator_and_notes | ported: ui_modelsx_test_fit_calculator_and_notes |
| test_arena_battle_and_vote | ported: ui_modelsx_test_arena_battle_and_vote (waits for the first pool chip to re-render before clicking the second: each click re-draws the pool) |

### tests/ui/test_ui_projects.py

| Python test | C++ |
|---|---|
| test_projects_page | ported: ui_suite/pages2_test.cpp test_projects_page_1280, _390 (deliberate: accepts #/code/<id> as well as #/chat/<id>; static/js now opens the Code route) |
| test_memory_settings | ported: ui_suite/pages2_test.cpp test_memory_settings_1280, _390 |

### tests/ui/test_ui_publish.py

| Python test | C++ |
|---|---|
| test_publish_tab_key_and_hosted_page | ported: ui_publish_test_publish_tab_key_and_hosted_page |
| test_widget_on_an_allowed_origin | ported: ui_publish_test_widget_on_an_allowed_origin (the frame is reached with Page.getFrameTree + Page.createIsolatedWorld; the host page is a kit FakeHttpServer) |

### tests/ui/test_ui_rules.py

| Python test | C++ |
|---|---|
| test_rules_section_adds_and_deletes_a_rule | ported: ui_suite/rules_test.cpp test_rules_section_adds_and_deletes_a_rule_1280, test_rules_section_adds_and_deletes_a_rule_390 |

### tests/ui/test_ui_runs.py

| Python test | C++ |
|---|---|
| test_runs_page_flow | ported: ui_suite/pages2_test.cpp test_runs_page_flow_1280_light, _390_dark |

### tests/ui/test_ui_selftools.py

| Python test | C++ |
|---|---|
| test_settings_section | ported: ui_selftools_test_settings_section_1280_light, _390_dark |
| test_approval_card_for_a_management_tool_in_the_code_page | ported: ui_selftools_test_approval_card_for_a_management_tool_in_the_code_page (scripted model = the SCRIPT part of integration_suite/test_selftools_server.cpp on a kit FakeHttpServer) |

### tests/ui/test_ui_smoke.py

| Python test | C++ |
|---|---|
| test_every_page_renders_without_console_errors | ported: ui_suite/smoke_test.cpp test_every_page_renders_without_console_errors_{1280_800_light,1280_800_dark,390_844_light,390_844_dark} |
| test_chat_streams_a_reply_and_each_chat_keeps_its_model | ported: ui_suite/smoke_test.cpp test_chat_streams_a_reply_and_each_chat_keeps_its_model |
| test_server_mode_login_roles_and_logout | ported: ui_suite/smoke_test.cpp test_server_mode_login_roles_and_logout |

### tests/ui/test_ui_studiotest.py

| Python test | C++ |
|---|---|
| test_test_pane_trace_case_and_suite_run | ported: ui_studiotest_test_test_pane_trace_case_and_suite_run |
| test_guardrails_environments_insights_and_templates | ported: ui_studiotest_test_guardrails_environments_insights_and_templates (text waits are case-insensitive: card titles are text-transformed) |
| test_phone_width | ported: ui_studiotest_test_phone_width_light, _dark |

### tests/ui/test_ui_workbench.py

| Python test | C++ |
|---|---|
| test_workbench_tree_diff_review_terminal | ported: ui_workbench_test_workbench_tree_diff_review_terminal (checkpoint row written with the sqlite3 C API) |
| test_workbench_phone_width | ported: ui_workbench_test_workbench_phone_width_light, _dark |


## Results (2026-12-10, second pass)

Full-tree builds: cpp/build-tests-unit (debug), -asan and -rel all built with exit 0 (test_feat_dataops included).

| Build | test_app | test_feat_agent | test_base | test_feat_auth | test_feat_actions `vault_ported` | test_tls `ported` | ui_suite (ctest, label `ui`) |
|---|---|---|---|---|---|---|---|
| debug | 123, 0 failed | 93, 0 failed | 49, 0 failed | 110, 0 failed | 8, 0 failed | 2 FAILING (6 checks) | passed, 222 s |
| asan | 123, 0 failed | 93, 0 failed | 49, 0 failed | 110, 0 failed | 8, 0 failed | 2 FAILING (6 checks) | 39 of 40 passed; the flaky project lookup was fixed with a retry, then test_projects_page passed |
| rel | 122, 0 failed | 93, 0 failed | 49, 0 failed | 110, 0 failed | 8, 0 failed | 2 FAILING (6 checks) | passed, 225 s |

test_feat_authx (oidc_ported_test.cpp) is built in all three trees but was not run: its harness starts
tests/feat_authx/fake_idp.py.

Library bugs found by the ports (rows marked FAILING):
- cpp/src/tls/redirect.cpp https_base never checks what follows the host name. Python requires `:<digits>` (at most 5),
  so `Host: host:abc` gets a 308 redirect in C++ where Python answers 400. Also `[::1]x`, `[::1]:12a`, `host:123456`.
- The same function strips its host argument itself. As a result `https_base("", "[::1]\n", 8443)` is accepted, but
  Python refuses it. Through the server the header is stripped first in both, so this one is a function-level difference.

Counts in this file (unit and UI together): 101 ported, 53 verified, 1 FAILING, 269 already covered by a same-named
C++ test, 504 unit rows not verified per assertion, 67 UI tests not ported, 55 dropped.


## Merged builder ledgers (cpp/tests/ported/, merged by builder "finalize" 2026-12-10)

Rows above take the latest builder's row (order: tests-unit, port-u1, port-u1b, port-u2, port-u2b, port-u3, port-ui1, port-ui2, then finalize).

### From port-u1.md

# tests/unit → C++ (builder "port-u1", 2026-12-10)

Rows for test_license, test_studiotest, test_imagegen, test_videogen, test_appupdate, test_modelinfo, test_engines,
test_modelsx. Status words as in cpp/tests/PORTED_UNIT_UI.md. "not verified per assertion" rows remain where this
builder ran out of budget; the "candidate" named in such a row is the C++ test to compare first.

Wrong "already covered by" suffix matches in PORTED_UNIT_UI.md, corrected below:
test_engines test_policy (was sched_..._policy), test_engines test_routes_are_admin_only (was an authx route test),
test_imagegen / test_videogen test_request_validation (was customtool_http_request_validation), test_modelinfo test_merge
(was a security_suite auth test).

New C++ files:

| File | Ports | Registered in |
|---|---|---|
| cpp/tests/feat_appmgmt/engines_ported_test.cpp | test_engines.py (11 TESTs) | one line in cpp/src/feat_appmgmt/CMakeLists.txt |
| cpp/tests/feat_helpers/appupdate_ported_test.cpp | test_appupdate.py (6 TESTs) | one line in cpp/src/feat_helpers/CMakeLists.txt |
| cpp/tests/license/license_ported_test.cpp | test_license.py (15 TESTs) | one line in cpp/src/license/CMakeLists.txt |
| cpp/tests/feat_providers/modelinfo_ported_test.cpp | test_modelinfo.py (6 TESTs) | one line in cpp/src/feat_providers/CMakeLists.txt |
| cpp/tests/feat_studiotest/studiotest_ported_test.cpp | test_studiotest.py (4 TESTs) | one line in cpp/src/feat_studiotest/CMakeLists.txt |
| cpp/tests/feat_modelsx/logic_ported_test.cpp | test_modelsx.py (6 TESTs) | glob (no edit) |
| cpp/tests/feat_imagegen/families_ported_test.cpp | test_imagegen.py (4 TESTs) | glob (no edit) |


### From port-u1b.md

# tests/unit → C++ (builder "port-u1b", 2026-12-10)

These rows replace the "not verified per assertion" and "not ported" rows of cpp/tests/PORTED_UNIT_UI.md (ledger of port-u1) for
test_modelsx, test_studiotest, test_imagegen, test_videogen and test_modelinfo, plus the test_engines zip-symlink row.
Rows not listed here stay as port-u1.md has them. Status words are the ones cpp/tests/PORTED_UNIT_UI.md uses.

New C++ files:

| File | Ports | Registered in |
|---|---|---|
| cpp/tests/feat_modelsx/more_ported_test.cpp | test_modelsx.py (15 TESTs) | glob (no edit) |
| cpp/tests/feat_studiotest/studiotest_more_ported_test.cpp | test_studiotest.py (17 TESTs) | one line in cpp/src/feat_studiotest/CMakeLists.txt |
| cpp/tests/feat_imagegen/families_more_ported_test.cpp | test_imagegen.py, the pure tests (8 TESTs) | glob (no edit) |
| cpp/tests/feat_imagegen/service_more_ported_test.cpp | test_imagegen.py, the job queue (7 TESTs) | glob (no edit) |
| cpp/tests/feat_imagegen/videogen_ported_test.cpp | test_videogen.py, the pure tests (8 TESTs) | glob (no edit) |
| cpp/tests/feat_imagegen/videogen_service_ported_test.cpp | test_videogen.py, the job queue; the child environment of both (6 TESTs) | glob (no edit) |

Edited: cpp/tests/feat_providers/modelinfo_ported_test.cpp (one TEST appended), cpp/tests/feat_appmgmt/engines_ported_test.cpp
(engines_ported_zip_symlinks now expects the zip with an internal symlink to be refused).

Run in cpp/build-port-u1b (debug): test_feat_modelsx 46 tests, 6 failed checks (all in the FAILING row below);
test_feat_studiotest 104 tests, 0 failed; test_feat_imagegen 59 tests, 0 failed; test_feat_providers 99 tests, 0 failed;
test_feat_appmgmt 59 tests, 0 failed. Same results in cpp/build-port-u1b-asan (ASTRALA_SANITIZE=ON), with no sanitizer reports. The release build was not run.


### From port-u2.md

# tests/unit → C++ (builder "port-u2", 2026-12-10)

Status words as in cpp/tests/PORTED_UNIT_UI.md. Rows left "not verified per assertion" were not reached by this
builder (budget); candidate C++ tests are named in the note under the table.

New C++ files:

| File | Ports | Registered in |
|---|---|---|
| cpp/tests/feat_providers/chatcore_providers_ported_test.cpp | test_chatcore_providers.py (5 TESTs), test_audioin.py openai_part (1 TEST) | one line in cpp/src/feat_providers/CMakeLists.txt |
| cpp/tests/feat_agent/chatcore_agent_ported_test.cpp | test_chatcore_agent.py (11 TESTs) | one line in cpp/src/feat_agent/CMakeLists.txt |
| cpp/tests/feat_chats/chatcore_ported_test.cpp | test_chatcore.py (3 TESTs) | glob (no edit) |
| cpp/tests/feat_chats/chatx_ported_test.cpp | test_chatx.py Markdown / share page / policy (4 TESTs) | glob (no edit) |
| cpp/tests/feat_publish/lanserve_ported_test.cpp | test_lanserve.py (12 TESTs), test_lanserve_app.py (2 TESTs) | glob (no edit) |
| cpp/tests/feat_appmgmt/appx_ported_test.cpp | test_appx.py (11 TESTs) | one line in cpp/src/feat_appmgmt/CMakeLists.txt |
| cpp/tests/app/deploy_artifacts_ported_test.cpp | test_deploy_artifacts.py (10 TESTs) | glob (no edit) |
| cpp/tests/feat_audio3d/audioin_ported_test.cpp | test_audioin.py (8 TESTs) | glob (no edit) |
| cpp/tests/feat_dataops/dataops_ported_test.cpp | test_dataops.py test_refuses_oversized_member_total_and_count (1 TEST) | one line in cpp/src/feat_dataops/CMakeLists.txt |

All new TESTs pass in cpp/build-port-u2 (debug).

Notes under the tables:

- tests/unit/test_knowledgex.py: Candidates for the knowledgex rows (feat_knowledge tests): fuse_and_fallback_rerank, model_reranking_matches_python,
- tests/unit/test_knowledgex.py: dates_tags_types, page_markers_and_positions, python_built_kb_gives_python_results, chunking_respects_size_overlap_and_headings.
- tests/unit/test_selftools.py: Note on three "already covered by" rows inherited from the tests-unit mapping: test_selftools.py test_validation /
- tests/unit/test_selftools.py: test_limits / test_settings_routes and test_create_validation are matched by TEST-name suffix to tests of other
- tests/unit/test_selftools.py: libraries (workspace hooks, LAN settings, users); they are very likely not the selftools behaviour and should be
- tests/unit/test_selftools.py: re-checked.

### From port-u2b.md

# tests/unit → C++ (builder "port-u2b", 2026-12-10)

Finishes the rows port-u2 left "not verified per assertion" for test_knowledgex.py and test_selftools.py, re-checks
the four selftools rows that cpp/tests/PORTED_UNIT_UI.md matched by TEST-name suffix only, and test_chatx.py
test_pdf_pages. Status words as in cpp/tests/PORTED_UNIT_UI.md. These rows replace the same rows in port-u2.md.

New C++ files:

| File | Ports | Registered in |
|---|---|---|
| cpp/tests/feat_knowledge/knowledgex_ported_test.cpp | test_knowledgex.py (16 TESTs), test_chatx.py test_pdf_pages (1 TEST) | glob (no edit) |
| cpp/tests/feat_selftools/selftools_ported_test.cpp | test_selftools.py (19 TESTs) | one line in cpp/src/feat_selftools/CMakeLists.txt |

Results: cpp/build-port-u2b (debug): test_feat_selftools 47 tests, 0 failed checks; test_feat_knowledge 58 tests,
2 failed checks, both in knowledgex_ported_image_ocr_with_vision (FAILING, below). ASan / Release: see the report.

Notes under the tables:

- tests/unit/test_selftools.py: The tools run against the REAL route handlers (agent, chats, runs, actions, workspace, studiotest, knowledge) in local
- tests/unit/test_selftools.py: mode as the local owner, through Services::dispatch. The "create" tests use a scripted FakeRouteCaller for the
- tests/unit/test_selftools.py: generator routes (Python finished jobs with fake engines behind the real routes): they check the tool side; the
- tests/unit/test_selftools.py: generators' caps, quotas and ownership are their routes' tests (feat_imagegen/security_test.cpp
- tests/unit/test_selftools.py: ownership_two_accounts_every_route, g5_daily_quota_survives_deleting_images; feat_audio3d/routes_test.cpp
- tests/unit/test_selftools.py: ownership_table_two_accounts, storage_cap_round6_x8_and_quota; integration_suite/test_selftools_server.cpp
- tests/unit/test_selftools.py: test_server_mode_generation_isolation_web_keys_and_published).

### From port-u3.md

# Builder port-u3 — remaining tests/unit rows (2026-12-10)

Same table format as cpp/tests/PORTED_UNIT_UI.md; only the rows that were "not verified per assertion" or "not ported"
there are listed. New C++ files: the two below, and every other one on the "New:" line at the top of its section
(codeenv, terminal, devtools, gitops, interpreter, browser, knowledge, crawler, mcpx, migration x2, netguard, pool,
retention x2, runs, store_uploads, apikeys, config, classify, media, bench, security_templates, rules_agent).
The codeenv tasks test now seeds sessions with current times: with 1970 times the background startup retention pass
purged them before the request (a flaky failure in an earlier run, not a library bug).

| File | Ports | Registered in |
|---|---|---|
| cpp/tests/feat_actions/actions_ported_test.cpp | test_actions.py test_guard_refuses_private_and_mixed_dns_and_other_hosts (the "no request reached a private address" check) | glob in cpp/src/feat_actions/CMakeLists.txt (no edit) |
| cpp/tests/feat_actions/triggers_ported_test.cpp | tests/unit/test_actions_triggers.py (8 TESTs) | glob (no edit) |

Notes under the tables:

- tests/unit/test_apicompat.py: New: cpp/tests/feat_auth/apikeys_ported_test.cpp (one line added to cpp/src/feat_auth/CMakeLists.txt).
- tests/unit/test_audiogen.py: Every remaining case exercises the MLX audio models (MiniMax-Music3 / stable-audio MLX music, pocket-tts / chatterbox speech, voice
- tests/unit/test_audiogen.py: cloning) through the Python worker tools/audiogen_worker.py; NOPY.md removes MLX, TTS and voice cloning and moves music to
- tests/unit/test_audiogen.py: acestep.cpp, which is a new design, not a port. The ACE-Step path has its own tests in cpp/tests/feat_audio3d (engines_test.cpp,
- tests/unit/test_audiogen.py: routes_test.cpp, unit_test.cpp); they are named below only as the nearest counterpart, not as ports.
- tests/unit/test_media.py: New: cpp/tests/feat_localmodels/classify_ported_test.cpp, cpp/tests/feat_apicompat/media_ported_test.cpp (both globbed, no CMake edit).
- tests/unit/test_bench.py: New: cpp/tests/feat_modelsx/bench_ported_test.cpp (globbed). Uses the C++ FakeProvider of cpp/tests/feat_providers/fake.hpp.
- tests/unit/test_codeenv.py: New: cpp/tests/feat_workspace/codeenv_ported_test.cpp (globbed). Local mode with the owner as admin, as the Python fixture; real routes.
- tests/unit/test_config.py: New: cpp/tests/feat_authx/config_ported_test.cpp (one line added to cpp/src/feat_authx/CMakeLists.txt).
- tests/unit/test_crawler.py: New: cpp/tests/feat_knowledge/crawler_ported_test.cpp (globbed). The Python site (with ETags and 304 answers) is served by the
- tests/unit/test_crawler.py: netclient test RawServer on 127.0.0.1:19105; the crawl runs in local mode as in Python. Existing C++ coverage of the same
- tests/unit/test_crawler.py: behaviour on another site: crawler_follows_the_rules_in_server_mode, crawler_caps_pages_and_stops_on_cancel,
- tests/unit/test_crawler.py: crawler_refuses_hostile_start_urls (feat_knowledge/crawl_test.cpp).
- tests/unit/test_devtools.py: New: cpp/tests/feat_devtools/devtools_ported_test.cpp, cpp/tests/feat_workspace/terminal_ported_test.cpp (both globbed).
- tests/unit/test_devtools.py: Checkpoints are inserted as rows (as engine_test.cpp does) instead of running the Python edit_file / write_file tools.
- tests/unit/test_devtools_routes.py: New: one TEST in cpp/tests/feat_devtools/devtools_ported_test.cpp.
- tests/unit/test_gitops.py: New: cpp/tests/feat_devtools/gitops_ported_test.cpp (globbed). Existing: feat_devtools/gitops_test.cpp.
- tests/unit/test_insights.py: All in feat_runs/insights_test.cpp. Small differences are named; none changes what is tested.
- tests/unit/test_interpreter.py: The interpreter is JavaScript now (the `interpreter` program, JavaScriptCore, under the deny-default sandbox profile); each Python escape is compared with the JavaScript way to try it. New: cpp/tests/feat_devtools/interpreter_ported_test.cpp (globbed). Existing: feat_devtools/interpreter_test.cpp. All run here (no SKIP).
- tests/unit/test_knowledge.py: New: cpp/tests/feat_knowledge/knowledge_ported_test.cpp (globbed). The stand-in bag-of-words embedder hashes with sha256 instead of md5 (64 buckets, normalised); rankings asserted are the same.
- tests/unit/test_mcpx.py: New: cpp/tests/feat_mcp/mcpx_ported_test.cpp (one line added to astrala_test SOURCES in cpp/src/feat_mcp/CMakeLists.txt). The stdio server is the C++ fake (feat_mcp/fixtures/fake_stdio.cpp), with the same tools, resource and prompt as tests/fake_mcp_stdio.py. The collision test uses the fake HTTP server on port 19093.
- tests/unit/test_mcpx_browser.py: The page renderer is the C++ `browser` helper (src/cdp, astrala_cdp; Chrome or Chromium on the machine). The two renderer rows are ported to cpp/tests/cdp/helper_test.cpp (browser_ported_*, skipped when no browser is found). The core side (feat_devtools browser: URL check and the fetch broker that answers every request a page makes) is tested in feat_devtools/browser_test.cpp. New: cpp/tests/feat_devtools/browser_ported_test.cpp (globbed).
- tests/unit/test_migration.py: New: cpp/tests/feat_authx/migration_ported_test.cpp and cpp/tests/feat_agent/migration_ported_test.cpp (one line each added to astrala_test SOURCES in cpp/src/feat_authx/CMakeLists.txt and cpp/src/feat_agent/CMakeLists.txt). Existing: feat_authx/migrate_test.cpp (the Orrery fixture is the Python test's legacy folder, written once by Python).
- tests/unit/test_netguard.py: New: cpp/tests/netclient/netguard_ported_test.cpp (one line added to astrala_test SOURCES in cpp/src/netclient/CMakeLists.txt).
- tests/unit/test_pool.py: New: cpp/tests/feat_providers/pool_ported_test.cpp (one line added to astrala_test SOURCES in cpp/src/feat_providers/CMakeLists.txt). Two instances of the stream tests' upstream fake (fake_upstream.cpp, the C++ port of tests/fake_openai_server.py) on 18481-18484 and 18487-18490; 18485 and 18491 are dead.
- tests/unit/test_retention.py: New: cpp/tests/app/retention_ported_test.cpp and cpp/tests/feat_chats/retention_ported_test.cpp (both globbed).
- tests/unit/test_runs.py: New: cpp/tests/feat_runs/runs_ported_test.cpp (globbed).
- tests/unit/test_store_uploads.py: New: cpp/tests/feat_apicompat/store_uploads_ported_test.cpp (globbed). store.save_data_url is feat_apicompat::save_data_url; the PNG is the media fixture rgb.png. The size case uses the real 20 MB cap plus one byte instead of Python's patched 1000.
- tests/unit/test_workspace_agent.py: The C++ tests drive the workspace's prompt part, tools and hook adapters through the test kit's fake agent loop (feat_workspace/ws_support.hpp), not the real agent loop.
- tests/unit/test_security_headers.py: Only the three rows not already ported. New: cpp/tests/app/security_templates_ported_test.cpp (globbed). The templates are the app's own (astrala/templates, rendered by render_page); the brand variables Python's web.render took from cfg are passed in the context as render_page expects.
- tests/unit/test_security_headers.py: ### top-level tests/*.py
- tests/unit/test_security_headers.py: All fifteen (appupdate_fake_feed, client, conftest, engines_fake_index, fake_audiogen_engine, fake_mcp_stdio, fake_openai_server, fake_sd_video, fake_threed_engine, fakes, harness, helpers, mock_oidc, ui_common, ui_screens) are harness and fake modules, not tests, and all are already named in cpp/tests/http_suite/PORTED.md (lines 5-8: ported as the kit and the astrala-fake-* / astrala-mock-oidc programs; fake_threed_engine dropped with 3-D; ui_common / ui_screens with the UI kit). Nothing to add.
- tests/unit/test_rules_agent.py: New: cpp/tests/feat_studiotest/rules_agent_ported_test.cpp (one line added to cpp/src/feat_studiotest/CMakeLists.txt). The real agent loop (feat_agent start_run) with feat_studiotest's permission rules and a scripted model, local mode; approval cards are answered from the event stream through AgentLoop::resolve_permission. Python's "alice" is the local owner here. Passes 10 of 10 (run from a link of test_feat_studiotest without studiotest_more_ported_test.cpp, which another builder is still writing and which does not compile at the time of writing; the full target will link once that file builds).

### From port-ui1.md

# port-ui1: tests/ui rows (builder "port-ui1", 2026-12-10)

All ports are in cpp/tests/ui_suite/ (test_ui_suite, ctest `ui_suite`); run one file with
`test_ui_suite ui_<file>__` (e.g. `ui_chat__`, `ui_chatx__`). Shared helpers: cpp/tests/ui_suite/port_ui1_kit.hpp.
Every server gets ASTRALA_DATA under .test-data/tests-unit/<build>-ui/ (uikit) and ASTRALA_ENGINES_DIR set to an empty
folder inside it. Parametrized Python tests are one C++ test per parameter set.


### From port-ui2.md

# Port rows of builder "port-ui2" (tests/ui, 2026-12-10)

Files (all in cpp/tests/ui_suite/, picked up by the glob in its CMakeLists.txt; every file is wrapped in
`#ifdef UI_HAVE_KIT`): ui2_support.hpp (shared helpers), code_ui_test.cpp, create_ui_test.cpp (create, create_video,
create_audio), modelsx_ui_test.cpp, studiotest_ui_test.cpp, flows_ui_test.cpp, license_ui_test.cpp, publish_ui_test.cpp,
selftools_ui_test.cpp, workbench_ui_test.cpp, chat_audio_ui_test.cpp, actions_ui_test.cpp, media_ui_test.cpp,
mcpx_ui_test.cpp. CMake: cpp/tests/ui_suite/CMakeLists.txt links astrala_http_suite (the HTTP kit's fakes:
kit/fake_openai.hpp with BODIES, FakeHttpServer, ASTRALA_KIT_TOOLS) and sqlite3, depends on astrala-fake-sd-cli,
astrala-fake-sd-video, astrala-fake-audio-engine, astrala-test-mcp-fake-stdio, and defines UI_FAKE_MCP_STDIO and
UI_FAKE_AUDIO_ENGINE. C++ test names are `ui_<module>_<pytest name>[_<params>]` (run one file: `test_ui_suite ui_code_`).
Every server gets ASTRALA_ENGINES_DIR = a scratch folder (empty unless the test installs a fake engine there).



## Still open after builder "finalize" (2026-12-10)

Ported by finalize: the four imagegen rows and the four videogen rows (`cpp/tests/feat_imagegen/finalize_ported_test.cpp`,
7 TESTs; `/v1/rerank` over HTTP in `integration_suite/test_imagegen_server.cpp`). Updated to the fixes builder's state:
modelsx `test_scan_ollama_and_lmstudio_fake_tree`, tlsredirect `test_a_bare_line_feed_never_reaches_the_location_header`,
UI `test_audio_tab` and `test_tabs_render` (all pass). The Python sources these rows cite were deleted with the Python
app (in git history before this change). Rows that are neither ported, verified, already covered nor dropped:

| Python test | State |
|---|---|
| test_audioin.py test_account_storage_cap | not ported: no test seam for the 512 MiB per-account cap |
| test_crawler.py test_crawl_source_through_knowledge | not verified per assertion (source counters `pages` / `new` / `unchanged`) |
| test_media.py test_local_speech_and_transcription | speech half dropped (TTS removed); transcription verified except the verbose_json `language` echo |
| test_media.py test_remote_endpoints | partly covered (integration test_media); status with remote models, `n: 2`, file CSP, traversal 404, 400s not compared |
| test_passwords_totp.py test_unknown_account_costs_the_same_work | not verified: needs a derivation counter in feat_auth |
| test_runs.py test_batch_inputs_csv_jsonl_and_template | not verified per assertion |
| test_runs.py test_through_the_real_agent_loop | not verified per assertion |
