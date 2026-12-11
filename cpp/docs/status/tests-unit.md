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
| cpp/tests/tls/redirect_ported_test.cpp | tests/unit/test_tlsredirect.py (2 TESTs, both FAILING) | one line in cpp/src/tls/CMakeLists.txt |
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
| test_template_mapping | not verified per assertion |
| test_extraction | already covered by extraction (feat_actions/engine_test.cpp) |
| test_execute_bearer_masks_echoed_secret | already covered by execute_bearer_masks_echoed_secret (feat_actions/engine_test.cpp) |
| test_api_key_in_query_and_basic_masked | already covered by api_key_in_query_and_basic_masked (feat_actions/engine_test.cpp) |
| test_other_users_secret_not_resolvable | already covered by other_users_secret_not_resolvable (feat_actions/engine_test.cpp) |
| test_oauth2_client_credentials_cached | already covered by oauth2_client_credentials_cached (feat_actions/engine_test.cpp) |
| test_guard_refuses_private_and_mixed_dns_and_other_hosts | not verified per assertion |
| test_redirects_same_origin_only | not verified per assertion |
| test_response_size_cap | not verified per assertion |
| test_openapi_operations_to_actions | already covered by openapi_operations_to_actions (feat_actions/engine_test.cpp) |
| test_openapi_yaml_safe_and_hostile_documents | already covered by openapi_yaml_safe_and_hostile_documents (feat_actions/engine_test.cpp) |

### tests/unit/test_actions_triggers.py

| Python test | C++ |
|---|---|
| test_valid_schedules | not verified per assertion |
| test_bad_or_too_frequent_schedules | not verified per assertion |
| test_next_fire | not verified per assertion |
| test_signature_verification | not verified per assertion |
| test_rate_limiter | not verified per assertion |
| test_payload_text | not verified per assertion |
| test_folder_snapshot_and_validation | not verified per assertion |
| test_clean_trigger | not verified per assertion |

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
| test_summary_scope | not verified per assertion |
| test_exports_respect_scope | already covered by analytics_exports_respect_scope (feat_chats/units_test.cpp) |
| test_filter_lists_name_only_the_accounts_own_agents_and_models | already covered by analytics_filter_lists_name_only_the_accounts_own_agents_and_models (feat_chats/units_test.cpp) |

### tests/unit/test_apicompat.py
C++ files citing it: feat_auth/units_test.cpp feat_apicompat/shapes_test.cpp

| Python test | C++ |
|---|---|
| test_anthropic_request_translation | already covered by anthropic_request_translation (feat_apicompat/shapes_test.cpp) |
| test_anthropic_thinking_maps_to_effort | already covered by anthropic_thinking_maps_to_effort (feat_apicompat/shapes_test.cpp) |
| test_anthropic_tool_choice | not verified per assertion |
| test_anthropic_stream_event_order_and_accumulation | already covered by anthropic_stream_event_order_and_accumulation (feat_apicompat/shapes_test.cpp) |
| test_anthropic_reasoning_hidden_unless_requested_and_stop_reasons | already covered by anthropic_reasoning_hidden_unless_requested_and_stop_reasons (feat_apicompat/shapes_test.cpp) |
| test_stop_scanner_holds_back_only_a_possible_prefix | already covered by stop_scanner_holds_back_only_a_possible_prefix (feat_apicompat/shapes_test.cpp) |
| test_ollama_messages_tool_ids_and_images | already covered by ollama_messages_tool_ids_and_images (feat_apicompat/shapes_test.cpp) |
| test_ollama_options_and_think | already covered by ollama_options_and_think (feat_apicompat/shapes_test.cpp) |
| test_ollama_collector_chat_and_generate | already covered by ollama_collector_chat_and_generate (feat_apicompat/shapes_test.cpp) |
| test_responses_translation_and_events | already covered by responses_translation_and_events (feat_apicompat/shapes_test.cpp) |
| test_old_api_keys_table_is_migrated | not verified per assertion |
| test_key_limits_validation_and_update | not verified per assertion |
| test_authenticate_x_api_key_and_no_cookie_fallback | not verified per assertion |
| test_local_mode_keys_are_optional_but_checked | not verified per assertion |

### tests/unit/test_appupdate.py
C++ files citing it: feat_helpers/appupdate_test.cpp feat_helpers/routes_test.cpp

| Python test | C++ |
|---|---|
| test_version_order | already covered by appupdate_version_order (feat_helpers/appupdate_test.cpp) |
| test_version_rejected | not verified per assertion |
| test_app_version_is_valid | not verified per assertion |
| test_rfc8032_vectors | already covered by ed25519_rfc8032_vectors (crypto/ed25519_test.cpp) |
| test_good_feed | not verified per assertion |
| test_signature_rejections | not verified per assertion |
| test_size_json_and_type_rejections | not verified per assertion |
| test_not_configured_fetches_nothing | already covered by test_not_configured_fetches_nothing (integration_suite/test_appupdate_server.cpp) |
| test_check_offers_newer_and_skip_remind | not verified per assertion |
| test_critical_cannot_be_skipped_but_can_be_postponed | not verified per assertion |
| test_equal_and_older_versions_not_offered | not verified per assertion |
| test_platform_and_minimum_os | not verified per assertion |
| test_errors_are_plain_and_keep_last_result | not verified per assertion |
| test_non_admin_sees_no_prompt | not verified per assertion |
| test_daily_limit | not verified per assertion |
| test_config_sources | not verified per assertion |
| test_user_agent_says_only_version_and_platform | not verified per assertion |
| test_loopback_seam_only_from_environment_and_not_bundled | not verified per assertion |
| test_fetch_refuses_non_https | not verified per assertion |
| test_tool_keygen_refuses_repo_and_writes_0600 | not verified per assertion |

### tests/unit/test_appx.py

| Python test | C++ |
|---|---|
| test_contrast_reference_values | not verified per assertion |
| test_palette_is_aa_for_named_colours | not verified per assertion |
| test_palette_is_aa_for_random_colours | not verified per assertion |
| test_clean_prefs_accepts_and_rejects | not verified per assertion |
| test_prefs_are_per_user | already covered by test_server_mode_prefs_are_per_user (integration_suite/test_appx_server.cpp) |
| test_lock_state_machine | already covered by appx_lock_state_machine (feat_appmgmt/appx_test.cpp) |
| test_lock_on_start_and_server_mode | not verified per assertion |
| test_sw_source_has_version_and_no_api_caching | not verified per assertion |
| test_manifest_is_valid | not verified per assertion |
| test_launch_agent_plist | not verified per assertion |
| test_every_locale_has_every_shell_key | not verified per assertion |
| test_i18n_module_fallback_in_node | not verified per assertion |
| test_theme_presets_meet_aa | not verified per assertion |

### tests/unit/test_appx_launcher.py

| Python test | C++ |
|---|---|
| test_make_app_builds_bundle_into_test_data | not verified per assertion |

### tests/unit/test_audiogen.py
Partly dropped: voice enrolment / cloning and TTS cases dropped (removed, NOPY.md); music job path moves to acestep.cpp (engines builder).
C++ files citing it: feat_helpers/host_test.cpp media/audio_test.cpp

| Python test | C++ |
|---|---|
| test_hook_classifies_music | not verified per assertion (or dropped, see above) |
| test_hook_leaves_speech_and_chat_alone | not verified per assertion (or dropped, see above) |
| test_find_snapshot_prefers_pinned_and_checks_shards | not verified per assertion (or dropped, see above) |
| test_worker_splits_long_text | not verified per assertion (or dropped, see above) |
| test_request_validation | already covered by customtool_http_request_validation (helperkit/customtool_test.cpp) |
| test_request_defaults_and_not_ready | not verified per assertion (or dropped, see above) |
| test_prepare_reference_trims_and_checks | not verified per assertion (or dropped, see above) |
| test_speech_job_library_and_ownership | not verified per assertion (or dropped, see above) |
| test_music_and_song_jobs | not verified per assertion (or dropped, see above) |
| test_voice_enrolment_clone_cache_and_isolation | not verified per assertion (or dropped, see above) |
| test_cancel_error_silence_quota_and_pending | not verified per assertion (or dropped, see above) |
| test_status_route_hides_admin_fields | not verified per assertion (or dropped, see above) |
| test_unsafe_snapshot_is_not_ready | not verified per assertion (or dropped, see above) |
| test_worker_refuses_pickle_and_remote_code | not verified per assertion (or dropped, see above) |
| test_downloads_skip_pickle_and_code | not verified per assertion (or dropped, see above) |

### tests/unit/test_audioin.py
C++ files citing it: media/audio_test.cpp media/sniff_test.cpp

| Python test | C++ |
|---|---|
| test_sniff_by_content_not_name | not verified per assertion |
| test_normalize_to_16k_mono_and_limits | not verified per assertion |
| test_duration_cap | not verified per assertion |
| test_m4a_and_flac_decode_without_ffmpeg | not verified per assertion |
| test_store_owner_only_and_delete | not verified per assertion |
| test_account_storage_cap | not verified per assertion |
| test_sweep_follows_chats_and_delete_my_data | not verified per assertion |
| test_model_without_audio_reads_a_marked_transcript | not verified per assertion |
| test_model_that_hears_gets_the_audio_part | not verified per assertion |
| test_someone_elses_clip_is_not_used | not verified per assertion |
| test_compaction_uses_the_transcript_even_for_a_model_that_hears | not verified per assertion |
| test_openai_part_refuses_paths_outside_media | not verified per assertion |
| test_native_detection_reads_llamacpp_props_and_reported_caps | not verified per assertion |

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
| test_bench_runs_cold_and_records | not verified per assertion |
| test_bench_records_failure_and_cancel | not verified per assertion |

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
| test_migration_from_phase1_database | not verified per assertion |
| test_org_fields_roundtrip_and_unknown_fields | already covered by org_fields_roundtrip_and_unknown_fields (feat_chats/units_test.cpp) |
| test_list_filters_sort_and_facets | already covered by list_filters_sort_and_facets (feat_chats/units_test.cpp) |
| test_update_meta_keeps_updated_and_transcript | already covered by update_meta_keeps_updated_and_transcript (feat_chats/units_test.cpp) |
| test_purge_global_agent_forever_and_keep | not verified per assertion |
| test_retention_plan_reads_settings_and_agents | not verified per assertion |

### tests/unit/test_chatcore_agent.py

| Python test | C++ |
|---|---|
| test_options_reach_params_when_supported | not verified per assertion |
| test_unsupported_options_are_reported_once_not_dropped_silently | not verified per assertion |
| test_invalid_options_refuse_the_run | not verified per assertion |
| test_stop_strings_cut_the_stream | not verified per assertion |
| test_prefill_native | not verified per assertion |
| test_prefill_fallback_instruction | not verified per assertion |
| test_continue_native_merges_into_one_message | not verified per assertion |
| test_continue_fallback_and_nothing_to_continue | not verified per assertion |
| test_temporary_stores_nothing | not verified per assertion |
| test_cwd_rules | already covered by ws_hook_output_capped_and_cwd_rules (feat_workspace/engine_test.cpp) |
| test_files_are_attached_to_the_user_turn | not verified per assertion |
| test_unknown_chat_fields_survive_a_run | not verified per assertion |

### tests/unit/test_chatcore_providers.py

| Python test | C++ |
|---|---|
| test_openai_compatible_shapes | not verified per assertion |
| test_llamacpp_shapes | not verified per assertion |
| test_ollama_native_shape | not verified per assertion |
| test_declared_features | not verified per assertion |
| test_stop_cutter | not verified per assertion |

### tests/unit/test_chatx.py
C++ files citing it: buildtools/generated_data_test.cpp docs/extract_test.cpp feat_chats/routes_test.cpp

| Python test | C++ |
|---|---|
| test_docx_paragraphs_tabs_and_tables | not verified per assertion |
| test_xlsx_sheets_shared_strings_and_cached_formula_values | not verified per assertion |
| test_pdf_pages | not verified per assertion |
| test_csv_tsv_text_and_code | not verified per assertion |
| test_truncation_is_marked | not verified per assertion |
| test_unknown_binary_is_refused | not verified per assertion |
| test_xml_entities_are_refused | not verified per assertion |
| test_zip_bomb_is_capped | not verified per assertion |
| test_damaged_office_files | not verified per assertion |
| test_markdown_basics | not verified per assertion |
| test_markdown_is_inert_with_hostile_input | not verified per assertion |
| test_share_page_with_hostile_transcript | not verified per assertion |
| test_compare_runs_retention | not verified per assertion |
| test_policy_covers_every_route | not verified per assertion |

### tests/unit/test_codeenv.py

| Python test | C++ |
|---|---|
| test_browse_lists_directories_only_with_git_probe | not verified per assertion |
| test_browse_refuses_bad_and_protected_paths | not verified per assertion |
| test_browse_caps_entries | not verified per assertion |
| test_recent_favourites_and_last | not verified per assertion |
| test_mkdir | not verified per assertion |
| test_info_git_and_project | not verified per assertion |
| test_tasks_list_only_default_agent_with_cwd | not verified per assertion |
| test_non_admin_refused_everywhere | not verified per assertion |
| test_policy_is_admin | not verified per assertion |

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
| test_oidc_secret_from_env_and_file_and_never_in_repr | not ported: Config.oidc_secret / repr() have no app-level C++ API (the client secret is read in feat_authx; see feat_authx tests) |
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
| test_normalize_and_same_site | not verified per assertion |
| test_crawl_local_site | not verified per assertion |
| test_incremental_recrawl_uses_etag | not verified per assertion |
| test_page_limit_and_progress | not verified per assertion |
| test_server_mode_refuses_private_and_redirect_to_private | not verified per assertion |
| test_crawl_source_through_knowledge | not verified per assertion |

### tests/unit/test_dataops.py
C++ files citing it: feat_dataops/archive_test.cpp

| Python test | C++ |
|---|---|
| test_backup_contents_and_manifest | already covered by cpp_backup_contents_and_manifest (feat_dataops/archive_test.cpp) |
| test_exclude_large_parts | not verified per assertion |
| test_secrets_need_password_or_second_confirmation | not verified per assertion |
| test_encryption_round_trip_and_wrong_password | not verified per assertion |
| test_encryption_detects_tampering_and_truncation | not verified per assertion |
| test_restore_on_fresh_folder_keeps_current_secrets | not verified per assertion |
| test_restore_older_schema_is_migrated | not verified per assertion |
| test_valid_minimal_archive | not verified per assertion |
| test_refuses_bad_names | not verified per assertion |
| test_refuses_links_and_devices | not verified per assertion |
| test_refuses_zip_bomb_ratio | not verified per assertion |
| test_refuses_oversized_member_total_and_count | not verified per assertion |
| test_refuses_manifest_problems | not verified per assertion |
| test_hash_mismatch_detected_at_extract | not verified per assertion |
| test_backup_names_are_checked | not verified per assertion |
| test_rotation | already covered by test_scheduled_backup_rotation (integration_suite/test_dataops.cpp) |
| test_export_user_only_own_data | not verified per assertion |
| test_delete_user_data | not verified per assertion |

### tests/unit/test_deploy_artifacts.py

| Python test | C++ |
|---|---|
| test_example_configs_load_without_warnings | not verified per assertion |
| test_server_example_is_a_proxied_server_with_entra_google_and_local_accounts | not verified per assertion |
| test_server_example_tls_alternative_is_valid | not verified per assertion |
| test_every_config_key_in_the_guide_exists | not verified per assertion |
| test_guide_mentions_every_oidc_preset_and_the_callback | not verified per assertion |
| test_server_requirements_are_requirements_minus_mlx | not verified per assertion |
| test_dockerfile_references_existing_files_and_runs_unprivileged | not verified per assertion |
| test_dockerignore_keeps_data_and_secrets_out | not verified per assertion |
| test_compose_file | not verified per assertion |
| test_nginx_conf | not verified per assertion |
| test_caddyfile | not verified per assertion |
| test_launchd_plist | not verified per assertion |
| test_systemd_unit | not verified per assertion |
| test_make_dev_cert_requires_a_directory | not verified per assertion |

### tests/unit/test_devtools.py
C++ files citing it: feat_devtools/engine_test.cpp

| Python test | C++ |
|---|---|
| test_hunks_round_trip | already covered by engine_hunks_round_trip (feat_devtools/engine_test.cpp) |
| test_hunks_random_round_trips | already covered by engine_hunks_random_round_trips (feat_devtools/engine_test.cpp) |
| test_render_hunks_shapes | not verified per assertion |
| test_resolve_in_refuses_escapes | already covered by engine_resolve_in_refuses_escapes (feat_devtools/engine_test.cpp) |
| test_tree_gitignore_and_secrets | already covered by engine_tree_gitignore_and_secrets (feat_devtools/engine_test.cpp) |
| test_roots_are_per_account | not verified per assertion |
| test_settings_validation | not verified per assertion |
| test_review_accept_reject_restores_exact_bytes | not verified per assertion |
| test_review_binary_whole_file_only | not verified per assertion |
| test_detect_commands_and_outline_and_todos | not verified per assertion |
| test_parse_summary | already covered by engine_parse_summary (feat_devtools/engine_test.cpp) |
| test_scrub_env | not verified per assertion |
| test_decide_rules_and_modes | not verified per assertion |
| test_runner_argv_no_shell_stop_and_timeout | not verified per assertion |

### tests/unit/test_devtools_routes.py
C++ files citing it: feat_devtools/routes_test.cpp

| Python test | C++ |
|---|---|
| test_flow | already covered by appupdate_updater_flow (feat_helpers/appupdate_test.cpp) |
| test_review_routes_and_session_ownership | not verified per assertion |
| test_non_admin_refused_everywhere | not verified per assertion |

### tests/unit/test_engines.py
Partly dropped: pip job and Python-package rollback cases dropped (no Python packages); archive and version cases belong to feat_appmgmt.
C++ files citing it: netclient/fetch_test.cpp feat_appmgmt/versions_test.cpp base/fs_test.cpp

| Python test | C++ |
|---|---|
| test_parse_pypi_filters_and_sorts | not verified per assertion (or dropped, see above) |
| test_parse_github_runtime_assets_and_digest | not verified per assertion (or dropped, see above) |
| test_parse_github_tag_prefix | not verified per assertion (or dropped, see above) |
| test_valid_version | not verified per assertion (or dropped, see above) |
| test_newer | not verified per assertion (or dropped, see above) |
| test_register_validates | not verified per assertion (or dropped, see above) |
| test_registry_covers_requirements | not verified per assertion (or dropped, see above) |
| test_check_url_refuses | not verified per assertion (or dropped, see above) |
| test_check_url_allows | not verified per assertion (or dropped, see above) |
| test_redirect_to_foreign_host_refused | not verified per assertion (or dropped, see above) |
| test_size_cap_and_rate_limit | not verified per assertion (or dropped, see above) |
| test_fake_index_only_loopback | not verified per assertion (or dropped, see above) |
| test_policy | already covered by sched_unloads_right_after_the_reply_by_default_policy (feat_providers/scheduler_test.cpp) |
| test_routes_are_admin_only | already covered by routes_admin_invitation_routes_are_admin_only (feat_authx/routes_test.cpp) |
| test_preview_lists_changes_and_flags_core | not verified per assertion (or dropped, see above) |
| test_version_must_be_listed_and_component_updatable | not verified per assertion (or dropped, see above) |
| test_core_change_needs_confirmation | not verified per assertion (or dropped, see above) |
| test_successful_install_and_downgrade | not verified per assertion (or dropped, see above) |
| test_failed_self_test_rolls_back | not verified per assertion (or dropped, see above) |
| test_one_job_at_a_time | not verified per assertion (or dropped, see above) |
| test_zip_traversal_refused | not verified per assertion (or dropped, see above) |
| test_zip_symlink_escape_refused | not verified per assertion (or dropped, see above) |
| test_zip_good_with_internal_symlink | not verified per assertion (or dropped, see above) |
| test_tar_guards | not verified per assertion (or dropped, see above) |
| test_runtime_install_verifies_digest_and_select | not verified per assertion (or dropped, see above) |
| test_maintainer_switch | not verified per assertion (or dropped, see above) |
| test_update_routes_off_by_default_list_read_only | not verified per assertion (or dropped, see above) |
| test_update_routes_on_with_maintainer | not verified per assertion (or dropped, see above) |
| test_setup_llama_pinned | not verified per assertion (or dropped, see above) |

### tests/unit/test_flows_model.py
C++ files citing it: feat_flows/model_test.cpp

| Python test | C++ |
|---|---|
| test_expressions | already covered by flows_pycompat_expressions (feat_flows/pycompat_test.cpp) |
| test_bad_expressions_are_refused | already covered by flows_bad_expressions_are_refused (feat_flows/model_test.cpp) |
| test_hostile_expressions_are_bounded | already covered by flows_hostile_expressions_are_bounded (feat_flows/model_test.cpp) |
| test_expression_variables_and_templates | not verified per assertion |
| test_entities | not verified per assertion |
| test_clean_keeps_shape_and_drops_junk | already covered by flows_clean_keeps_shape_and_drops_junk (feat_flows/model_test.cpp) |
| test_validation_accepts_a_good_flow | already covered by flows_validation_accepts_a_good_flow (feat_flows/model_test.cpp) |
| test_validation_finds_problems | already covered by flows_validation_finds_problems (feat_flows/model_test.cpp) |
| test_loop_through_a_question_is_fine_and_globals_need_prefix | not verified per assertion |
| test_two_enabled_system_flows_of_one_kind_and_intent_needs_description | not verified per assertion |
| test_parse_intent | already covered by flows_parse_intent (feat_flows/model_test.cpp) |
| test_state_is_checked_against_existing_flows | already covered by flows_state_is_checked_against_existing_flows (feat_flows/model_test.cpp) |

### tests/unit/test_flows_runtime.py
C++ files citing it: feat_flows/runtime_test.cpp

| Python test | C++ |
|---|---|
| test_multi_turn_question_condition_tool | already covered by flows_multi_turn_question_condition_tool (feat_flows/runtime_test.cpp) |
| test_state_survives_a_restart_and_is_per_conversation | not verified per assertion |
| test_temporary_chat_keeps_state_in_topic_state_and_rejects_tampering | not verified per assertion |
| test_step_limit_stops_a_long_flow | already covered by flows_step_limit_stops_a_long_flow (feat_flows/runtime_test.cpp) |
| test_generate_node_and_custom_error_flow | already covered by flows_generate_node_and_custom_error_flow (feat_flows/runtime_test.cpp) |
| test_intent_recognition_is_cached_and_unsure_goes_to_fallback | not verified per assertion |
| test_greeting_escalate_default_and_no_match_goes_to_model | already covered by flows_greeting_escalate_default_and_no_match_goes_to_model (feat_flows/runtime_test.cpp) |
| test_interrupt_handoff_skip_known_and_end_conversation | already covered by flows_interrupt_handoff_skip_known_and_end_conversation (feat_flows/runtime_test.cpp) |
| test_handoff_to_another_agent | not verified per assertion |
| test_old_topics_and_plain_agents_still_work | not verified per assertion |
| test_flows_with_errors_never_run | not verified per assertion |

### tests/unit/test_gitops.py
C++ files citing it: feat_devtools/gitops_test.cpp

| Python test | C++ |
|---|---|
| test_stage_unstage_discard_one_hunk | not verified per assertion |
| test_crlf_round_trip | not verified per assertion |
| test_no_newline_at_eof | not verified per assertion |
| test_rename_and_binary_are_whole_file | not verified per assertion |
| test_quoted_paths_parse | not verified per assertion |
| test_commit_branch_log_show_stash | not verified per assertion |
| test_not_a_repository | not verified per assertion |
| test_hostile_refs | not verified per assertion |
| test_hostile_paths | not verified per assertion |
| test_hostile_repository_config_does_not_execute | not verified per assertion |

### tests/unit/test_gpu_jobs.py
C++ files citing it: proc/locks_test.cpp feat_providers/misc_test.cpp

| Python test | C++ |
|---|---|
| test_heavy_jobs_run_one_at_a_time | not verified per assertion |
| test_lock_is_released_when_a_job_fails | not verified per assertion |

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
| test_classify | not verified per assertion |
| test_classify_leaves_chat_models_alone | not verified per assertion |
| test_turbo_detection_and_defaults | not verified per assertion |
| test_local_models_resolve_companions | not verified per assertion |
| test_bundle_status | not verified per assertion |
| test_sdcpp_args_turbo | not verified per assertion |
| test_request_validation | already covered by customtool_http_request_validation (helperkit/customtool_test.cpp) |
| test_request_rounds_to_multiple_of_32 | not verified per assertion |
| test_job_runs_stores_per_user_and_frees_memory | not verified per assertion |
| test_cancel_running_and_queued | not verified per assertion |
| test_engine_error_is_reported | not verified per assertion |
| test_quota_and_pending_limit | not verified per assertion |
| test_retention_purges_rows_and_files | not verified per assertion |
| test_no_model_and_no_edit_support | not verified per assertion |
| test_sdcpp_process_exits_after_job_and_on_cancel | not verified per assertion |
| test_child_env_has_no_secrets | not verified per assertion |
| test_feature_policy_and_hook | not verified per assertion |
| test_reranker_classified_and_served_then_stopped_when_idle | not verified per assertion |
| test_every_family_resolves_its_companions | not verified per assertion |
| test_exact_sdcpp_arguments_per_family | not verified per assertion |
| test_qwen_image_21_arguments_unchanged | not verified per assertion |
| test_bundles_per_family | not verified per assertion |
| test_strength_and_edit_only | not verified per assertion |
| test_image_job_waits_for_other_heavy_job | not verified per assertion |

### tests/unit/test_insights.py
C++ files citing it: feat_runs/insights_test.cpp db/schema_test.cpp

| Python test | C++ |
|---|---|
| test_every_aggregation_handles_empty_data | already covered by insights_every_aggregation_handles_empty_data (feat_runs/insights_test.cpp) |
| test_empty_values | not verified per assertion |
| test_bounds_are_capped_and_ordered | already covered by insights_bounds_are_capped_and_ordered (feat_runs/insights_test.cpp) |
| test_latency_components | not verified per assertion |
| test_latency_queue_column_when_recorded | not verified per assertion |
| test_latency_scope | not verified per assertion |
| test_heatmap_time_zone_boundaries | already covered by insights_heatmap_time_zone_boundaries (feat_runs/insights_test.cpp) |
| test_context_growth | already covered by insights_context_growth (feat_runs/insights_test.cpp) |
| test_tokens_by_each_dimension_and_csv | already covered by insights_tokens_by_each_dimension_and_csv (feat_runs/insights_test.cpp) |
| test_parse_quant | not verified per assertion |
| test_quantization_groups | not verified per assertion |
| test_ratings_series_and_ownership | already covered by insights_ratings_series_and_ownership (feat_runs/insights_test.cpp) |
| test_size_class_and_energy_cost | not verified per assertion |
| test_prefs_validation | already covered by appx_prefs_validation (feat_appmgmt/appx_test.cpp) |
| test_admin_usage | already covered by insights_admin_usage (feat_runs/insights_test.cpp) |
| test_alert_validation | not verified per assertion |
| test_alert_evaluation | not verified per assertion |
| test_reports_write_list_prune_and_path_guard | not verified per assertion |
| test_memory_timeline_and_purge | already covered by insights_memory_timeline_and_purge (feat_runs/insights_test.cpp) |

### tests/unit/test_interpreter.py
C++ files citing it: feat_devtools/interpreter_test.cpp

| Python test | C++ |
|---|---|
| test_basic_analysis_with_files_and_table | not verified per assertion |
| test_network_is_blocked | not verified per assertion |
| test_home_and_data_folder_are_not_readable | not verified per assertion |
| test_writes_outside_workdir_are_blocked | not verified per assertion |
| test_no_subprocess_no_fork_bomb | not verified per assertion |
| test_timeout_memory_and_output_caps | not verified per assertion |
| test_environment_carries_no_secrets | not verified per assertion |
| test_bad_input_files_refused | not verified per assertion |

### tests/unit/test_knowledge.py
C++ files citing it: feat_knowledge/text_test.cpp

| Python test | C++ |
|---|---|
| test_chunking_respects_size_overlap_and_headings | already covered by chunking_respects_size_overlap_and_headings (feat_knowledge/text_test.cpp) |
| test_tokenize_and_bm25_ranking | already covered by tokenize_and_bm25_ranking (feat_knowledge/text_test.cpp) |
| test_index_and_search_all_methods | not verified per assertion |
| test_hybrid_fuses_both_rankings | not verified per assertion |
| test_bm25_only_kb_has_no_vectors_and_falls_back | not verified per assertion |
| test_remove_source_and_empty_kb | not verified per assertion |

### tests/unit/test_knowledgex.py
C++ files citing it: docs/extract_test.cpp feat_knowledge/text_test.cpp

| Python test | C++ |
|---|---|
| test_fallback_rerank_prefers_phrase_and_coverage | not verified per assertion |
| test_model_rerank_through_rerank_endpoint | not verified per assertion |
| test_model_rerank_failure_falls_back | not verified per assertion |
| test_search_with_rerank_reports_before_order | not verified per assertion |
| test_kb_settings_are_validated | already covered by kb_settings_are_validated (feat_knowledge/text_test.cpp) |
| test_rewrite_uses_context_and_multi_query | not verified per assertion |
| test_rewrite_failure_is_harmless | not verified per assertion |
| test_small_to_big_returns_parent_section | not verified per assertion |
| test_filters_by_source_type_tag_date | not verified per assertion |
| test_chunk_positions_pages_and_citations | not verified per assertion |
| test_edits_and_disabled_chunks_survive_reindex | not verified per assertion |
| test_ivf_recall_and_auto_switch | not verified per assertion |
| test_search_uses_ivf_when_forced | not verified per assertion |
| test_score_run_recall_and_mrr | already covered by score_run_recall_and_mrr (feat_knowledge/text_test.cpp) |
| test_pptx_text_notes_and_guards | not verified per assertion |
| test_html_readable_epub_eml_rtf_json_front_matter | not verified per assertion |
| test_audio_through_transcriber_and_missing_engine | not verified per assertion |
| test_image_ocr_with_vision | not verified per assertion |

### tests/unit/test_lanserve.py
C++ files citing it: feat_publish/conformance_test.cpp feat_publish/lan_test.cpp

| Python test | C++ |
|---|---|
| test_published_surface_passes_and_is_marked | not verified per assertion |
| test_everything_else_is_404 | not verified per assertion |
| test_wrong_methods_are_404 | not verified per assertion |
| test_raw_path_must_match_the_decoded_path | not verified per assertion |
| test_other_scope_types_never_reach_the_app | not verified per assertion |
| test_host_header_validation | not verified per assertion |
| test_missing_or_duplicate_host_is_refused | not verified per assertion |
| test_names_for_all_interfaces_and_a_single_address | not verified per assertion |
| test_credentials_are_sanitised | not verified per assertion |
| test_openai_route_needs_a_web_key_here | not verified per assertion |
| test_body_limit_applies_before_the_app | not verified per assertion |
| test_scope_marker_cannot_come_from_a_header | not verified per assertion |
| test_hooks_make_a_lan_request_nobody_and_use_the_gate_host_verdict | not verified per assertion |
| test_allow_list_text_lists_every_rule | not verified per assertion |
| test_listener_starts_stops_and_reports_a_busy_port | not verified per assertion |

### tests/unit/test_lanserve_app.py

| Python test | C++ |
|---|---|
| test_a_lan_request_is_never_the_local_owner | not verified per assertion |
| test_host_check_uses_the_gate_verdict_only_for_lan_requests | not verified per assertion |
| test_gate_in_front_of_the_real_app | not verified per assertion |

### tests/unit/test_license.py
C++ files citing it: buildtools/dev_license_test.cpp feat_appmgmt/license_test.cpp

| Python test | C++ |
|---|---|
| test_valid_licence_round_trip | not verified per assertion |
| test_key_id_is_spki_sha256_prefix | not verified per assertion |
| test_machine_code_formula | not verified per assertion |
| test_error_malformed_and_too_large | not verified per assertion |
| test_error_unknown_key_bad_signature_wrong_product | not verified per assertion |
| test_error_time_machine_revoked | not verified per assertion |
| test_updates_covered | not verified per assertion |
| test_canonical_form_rejections_even_with_valid_signature | not verified per assertion |
| test_field_types_and_ranges | not verified per assertion |
| test_signature_encoding_tricks | not verified per assertion |
| test_revocation_list_is_not_a_licence_and_vice_versa | not verified per assertion |
| test_mutated_licences_are_never_accepted | not verified per assertion |
| test_only_p256_keys_load | not verified per assertion |
| test_evaluate_trial_states | not verified per assertion |
| test_evaluate_licensed_expired_invalid_seats | not verified per assertion |
| test_evaluate_clock_rollback | not verified per assertion |
| test_build_config_sources | not verified per assertion |
| test_machine_uuid_uses_fixed_argv | not verified per assertion |
| test_dev_tool_refuses_repo_and_issues | not verified per assertion |
| test_wrappers_refuse_work_when_blocked | not verified per assertion |
| test_low_s_required_and_dev_tool_normalises | not verified per assertion |
| test_check_order_decides_the_code | not verified per assertion |
| test_retired_key | already covered by license_retired_key (license/license_test.cpp) |
| test_updates_ended_is_a_status | already covered by license_updates_ended_is_a_status (license/license_test.cpp) |
| test_reference_field_limits | not verified per assertion |
| test_revocation_list_limits | not verified per assertion |
| test_evaluate_trial_seats_and_rollback_floor | not verified per assertion |
| test_generator_output_verifies_in_python | not verified per assertion |
| test_python_and_reference_judge_alike | not verified per assertion |
| test_python_vector_embedded_in_cpp_tests_verifies | not verified per assertion |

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
| test_validate_refuses_shell_strings_and_bad_env | not verified per assertion |
| test_sanitize_hidden_chars_tags_and_instructions | not verified per assertion |
| test_pinning_withholds_changed_definitions_until_approved | not verified per assertion |
| test_collision_free_names_and_withheld_tool | not verified per assertion |
| test_stdio_lifecycle_call_restart_secret_and_shutdown | not verified per assertion |
| test_stdio_missing_command_backs_off_and_gives_up | not verified per assertion |
| test_tool_definition_change_after_restart_is_withheld | not verified per assertion |

### tests/unit/test_mcpx_browser.py
C++ files citing it: feat_devtools/browser_test.cpp

| Python test | C++ |
|---|---|
| test_local_mode_renders_text_and_screenshot | not verified per assertion |
| test_guarded_refuses_private_address | not verified per assertion |
| test_only_http_schemes | not verified per assertion |
| test_guarded_intercepts_every_subrequest | not verified per assertion |
| test_downloads_are_not_saved | not verified per assertion |

### tests/unit/test_media.py
Partly dropped: TTS / voice cases dropped (removed, NOPY.md); image parts belong to feat_imagegen.

| Python test | C++ |
|---|---|
| test_classify_tasks | not verified per assertion (or dropped, see above) |
| test_embedding_flag_and_audio_and_vision_flags | not verified per assertion (or dropped, see above) |
| test_library_scan_reports_media_tasks | not verified per assertion (or dropped, see above) |
| test_split_sentences_and_wav | not verified per assertion (or dropped, see above) |
| test_files_are_per_account_and_typed | not verified per assertion (or dropped, see above) |
| test_retention_cleanup | not verified per assertion (or dropped, see above) |
| test_status_local_defaults | not verified per assertion (or dropped, see above) |
| test_local_speech_and_transcription | not verified per assertion (or dropped, see above) |
| test_auth_is_enforced | not verified per assertion (or dropped, see above) |
| test_idle_unload | already covered by test_real_model_chat_tool_api_and_idle_unload (integration_suite/test_smoke_real_model.cpp) |
| test_remote_endpoints | not verified per assertion (or dropped, see above) |
| test_embeddings_route | not verified per assertion (or dropped, see above) |
| test_generate_image_tool | not verified per assertion (or dropped, see above) |
| test_maintenance_uses_retention_setting | not verified per assertion (or dropped, see above) |

### tests/unit/test_migration.py
C++ files citing it: feat_authx/migrate_test.cpp

| Python test | C++ |
|---|---|
| test_migration | not verified per assertion |
| test_fresh_folder_needs_nothing | not verified per assertion |
| test_only_ini_keys_left | not verified per assertion |
| test_orrery_env_vars_are_honoured | not verified per assertion |

### tests/unit/test_modelinfo.py
Partly dropped: MLX model introspection cases dropped (MLX removed); GGUF cases belong to feat_providers.
C++ files citing it: feat_providers/modelinfo_test.cpp

| Python test | C++ |
|---|---|
| test_template_heuristics | not verified per assertion (or dropped, see above) |
| test_effort_levels_default_and_literals | not verified per assertion (or dropped, see above) |
| test_effort_wins_over_enable_thinking | not verified per assertion (or dropped, see above) |
| test_thinking_word_in_text_or_attr_is_not_a_switch | not verified per assertion (or dropped, see above) |
| test_other_think_markers_always | not verified per assertion (or dropped, see above) |
| test_empty_template_unknown_tools | not verified per assertion (or dropped, see above) |
| test_gguf_reader_all_types | not verified per assertion (or dropped, see above) |
| test_gguf_reader_max_array | not verified per assertion (or dropped, see above) |
| test_gguf_per_layer_head_count_kv | not verified per assertion (or dropped, see above) |
| test_gguf_bad_files | not verified per assertion (or dropped, see above) |
| test_from_gguf | not verified per assertion (or dropped, see above) |
| test_gguf_without_template | not verified per assertion (or dropped, see above) |
| test_gguf_speed_synthetic | not verified per assertion (or dropped, see above) |
| test_real_lfm3_gguf | not verified per assertion (or dropped, see above) |
| test_mlx_dir_basic | not verified per assertion (or dropped, see above) |
| test_mlx_dir_sentinel_and_jinja_file | not verified per assertion (or dropped, see above) |
| test_mlx_dir_tokenizer_max_and_template_list | not verified per assertion (or dropped, see above) |
| test_mlx_dir_vlm_text_config_and_json_template | not verified per assertion (or dropped, see above) |
| test_mlx_dir_audio_and_processor | not verified per assertion (or dropped, see above) |
| test_mlx_dir_missing_or_corrupt | not verified per assertion (or dropped, see above) |
| test_ollama_thinking_tools | not verified per assertion (or dropped, see above) |
| test_ollama_gptoss_effort | not verified per assertion (or dropped, see above) |
| test_ollama_plain | not verified per assertion (or dropped, see above) |
| test_ollama_without_capabilities_uses_template | not verified per assertion (or dropped, see above) |
| test_llamacpp_props | not verified per assertion (or dropped, see above) |
| test_lmstudio_models | not verified per assertion (or dropped, see above) |
| test_openai_models | not verified per assertion (or dropped, see above) |
| test_reasoning_params_none | not verified per assertion (or dropped, see above) |
| test_reasoning_params_toggle | not verified per assertion (or dropped, see above) |
| test_reasoning_params_effort | not verified per assertion (or dropped, see above) |
| test_reasoning_params_effort_clamping | not verified per assertion (or dropped, see above) |
| test_reasoning_params_always | not verified per assertion (or dropped, see above) |
| test_estimate_context_memory | not verified per assertion (or dropped, see above) |
| test_clamp_context | not verified per assertion (or dropped, see above) |
| test_merge | already covered by test_squatted_address_goes_to_the_proven_owner_without_a_merge (security_suite/test_auth.cpp) |
| test_merge_observed_wins | not verified per assertion (or dropped, see above) |
| test_observe | already covered by modelinfo_merge_and_observe (feat_providers/modelinfo_test.cpp) |
| test_info_cache | not verified per assertion (or dropped, see above) |
| test_info_cache_corrupt | not verified per assertion (or dropped, see above) |
| test_fingerprint_path | not verified per assertion (or dropped, see above) |

### tests/unit/test_modelsx.py
Partly dropped: MLX-specific estimator / conversion cases dropped; the rest belongs to feat_modelsx.
C++ files citing it: jinja/helper_test.cpp feat_modelsx/golden_test.cpp feat_modelsx/template_test.cpp feat_modelsx/routes_test.cpp

| Python test | C++ |
|---|---|
| test_estimate_adds_parts_and_applies_factor | not verified per assertion (or dropped, see above) |
| test_estimate_unknown_arch_is_approximate_and_bounded | not verified per assertion (or dropped, see above) |
| test_calibration_median_and_clamp | not verified per assertion (or dropped, see above) |
| test_limit_budget_battery_and_verdict | not verified per assertion (or dropped, see above) |
| test_auto_context | not verified per assertion (or dropped, see above) |
| test_fit_for_size_from_search_results | not verified per assertion (or dropped, see above) |
| test_gguf_parts_and_lora_paths | not verified per assertion (or dropped, see above) |
| test_pressure_parsers | not verified per assertion (or dropped, see above) |
| test_pmset_parser | not verified per assertion (or dropped, see above) |
| test_readers_return_a_shape_on_this_machine | not verified per assertion (or dropped, see above) |
| test_due_preloads_once_per_day_and_weekday | not verified per assertion (or dropped, see above) |
| test_settings_validation | not verified per assertion (or dropped, see above) |
| test_elo_replay | not verified per assertion (or dropped, see above) |
| test_pick_pair | not verified per assertion (or dropped, see above) |
| test_routing_rules | not verified per assertion (or dropped, see above) |
| test_fallback_order | not verified per assertion (or dropped, see above) |
| test_disk_report_duplicates_and_unused | not verified per assertion (or dropped, see above) |
| test_scan_ollama_and_lmstudio_fake_tree | not verified per assertion (or dropped, see above) |
| test_render_template_and_sandbox | not verified per assertion (or dropped, see above) |
| test_bench_prompt_sizes | not verified per assertion (or dropped, see above) |
| test_admission_refuses_and_warns | already covered by service_admission_refuses_and_warns (feat_modelsx/service_test.cpp) |
| test_estimator_drives_the_budget_two_models_fit | not verified per assertion (or dropped, see above) |
| test_measurements_calibrate | not verified per assertion (or dropped, see above) |
| test_pressure_unloads_only_idle_models | not verified per assertion (or dropped, see above) |
| test_preload_step_loads_politely | not verified per assertion (or dropped, see above) |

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
| test_is_public_ip_accepts_address_objects_and_brackets | not verified per assertion |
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
| test_tag_parser_starts_in_think_and_xml_function_calls | not verified per assertion |
| test_parse_arguments | already covered by parser_parse_arguments (feat_providers/parser_test.cpp) |
| test_classify_model_files | not verified per assertion |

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
| test_failover_skips_a_dead_backend_and_remembers_it | not verified per assertion |
| test_all_backends_down_is_a_clear_error | not verified per assertion |
| test_requests_spread_over_backends | not verified per assertion |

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
| test_shared_between_instances | not verified per assertion |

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
| test_purge_with_custom_days_and_uploads | not verified per assertion |
| test_clear_is_per_user | already covered by clear_is_per_user (db/history_test.cpp) |
| test_session_owner_never_changes | not verified per assertion |

### tests/unit/test_rules_agent.py

| Python test | C++ |
|---|---|
| test_deny_rule_refuses_in_every_mode_including_auto | not verified per assertion |
| test_global_deny_beats_account_allow | already covered by rules_deny_beats_allow_and_global_deny_beats_account_allow (feat_studiotest/rules_test.cpp) |
| test_allow_rule_skips_the_prompt_in_ask_mode_but_only_for_its_owner | not verified per assertion |
| test_plan_mode_stays_read_only_with_an_allow_rule | not verified per assertion |
| test_published_policy_is_not_widened_by_rules | not verified per assertion |
| test_suggestion_round_trip_and_forged_rule | not verified per assertion |
| test_write_folder_deny_and_data_folder_still_protected | not verified per assertion |
| test_offline_filters_and_refuses | not verified per assertion |
| test_audit_rows_for_every_action_with_redaction | not verified per assertion |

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
| test_non_interactive_run_is_refused_at_once | not verified per assertion |
| test_cancel_queued_and_running | already covered by runs_cancel_queued_and_running (feat_runs/runs_test.cpp) |
| test_attach_live_subscriber_gets_events | not verified per assertion |
| test_recover_after_restart | not verified per assertion |
| test_retention_purges_old_runs_and_events | already covered by runs_retention_purges_old_runs_and_events (feat_runs/runs_test.cpp) |
| test_clean_spec_validation | not verified per assertion |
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
| test_templates_autoescape_everything | not ported here: template output is checked byte-for-byte by templates_match_jinja_fixtures (app/units_test.cpp); this test's own assertions not compared |
| test_templates_have_no_inline_script_or_handlers | not ported here: template output is checked byte-for-byte by templates_match_jinja_fixtures (app/units_test.cpp); this test's own assertions not compared |
| test_html_response_sets_csp_nonce_and_no_store | not ported here: template output is checked byte-for-byte by templates_match_jinja_fixtures (app/units_test.cpp); this test's own assertions not compared |

### tests/unit/test_selftools.py
C++ files citing it: feat_selftools/routes_test.cpp

| Python test | C++ |
|---|---|
| test_catalogue_is_well_formed | not verified per assertion |
| test_registered_as_agent_tools_marked_like_the_ui_expects | not verified per assertion |
| test_validation | already covered by ws_hook_validation (feat_workspace/engine_test.cpp) |
| test_agents_create_update_topics_duplicate_delete | not verified per assertion |
| test_knowledge_tools | not verified per assertion |
| test_other_areas_happy_paths | not verified per assertion |
| test_chat_tools_rename_read_delete | not verified per assertion |
| test_ask_mode_asks_with_a_description_and_deny_does_nothing | not verified per assertion |
| test_auto_mode_runs_plain_changes_but_always_ask_still_asks | not verified per assertion |
| test_limits | already covered by ws_routes_texts_and_import_limits (feat_workspace/routes_test.cpp) |
| test_in_app_availability | not verified per assertion |
| test_settings_routes | already covered by lanserve_settings_routes (feat_publish/lan_test.cpp) |
| test_create_area_in_catalogue_and_marked_like_other_changes | not verified per assertion |
| test_create_validation | already covered by users_create_validation (feat_auth/units_test.cpp) |
| test_image_generate_status_list_3d_from_gallery_and_isolation | not verified per assertion |
| test_video_returns_promptly_then_status_and_cancel | not verified per assertion |
| test_speech_and_music | not verified per assertion |
| test_per_account_job_cap_refuses_through_tool_and_route | not verified per assertion |
| test_daily_quotas_refuse_through_tool_and_route | not verified per assertion |
| test_generation_asks_in_ask_mode_and_deny_starts_nothing | not verified per assertion |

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
| test_real_png_is_saved_once | not verified per assertion |
| test_label_does_not_decide_the_type | not verified per assertion |
| test_non_images_are_refused | not verified per assertion |
| test_other_urls_are_refused | not verified per assertion |
| test_oversized_data_is_refused | not verified per assertion |

### tests/unit/test_studiotest.py
C++ files citing it: feat_agent/seams_test.cpp feat_studiotest/guardrails_test.cpp feat_studiotest/guard_test.cpp feat_studiotest/studiotest_test.cpp

| Python test | C++ |
|---|---|
| test_deterministic_evaluators | not verified per assertion |
| test_bad_expectations_are_refused | not verified per assertion |
| test_regex_evaluator_is_safe_on_hostile_reply | not verified per assertion |
| test_judge_is_labelled_and_not_decided_here | not verified per assertion |
| test_trace_collects_steps | not verified per assertion |
| test_run_case_with_judge_and_multiple_turns | not verified per assertion |
| test_run_case_survives_a_broken_turn_and_errors_fail | not verified per assertion |
| test_diff_runs | not verified per assertion |
| test_case_from_transcript_and_suite_import_export | not verified per assertion |
| test_templates_are_complete_and_valid | not verified per assertion |
| test_solution_masks_secrets_and_round_trips | not verified per assertion |
| test_env_values | not verified per assertion |
| test_env_names_and_substitution | not verified per assertion |
| test_scan_gaps | not verified per assertion |
| test_input_block_never_reaches_the_model | not verified per assertion |
| test_input_redaction_reaches_the_model_redacted | not verified per assertion |
| test_moderation_blocks_and_fails_closed | not verified per assertion |
| test_reply_checks_happen_before_the_transcript | not verified per assertion |
| test_tool_injection_is_flagged_and_unconfigured_agents_untouched | not verified per assertion |
| test_traced_turns_and_test_runs_stay_out_of_metrics | not verified per assertion |
| test_judge_uses_the_model | not verified per assertion |
| test_retrieved_injection_is_wrapped_in_place | not verified per assertion |
| test_reasoning_gets_the_content_rules_and_a_split_phrase_is_never_partly_released | already covered by guard_reasoning_gets_the_content_rules_and_a_split_phrase_is_never_partly_released (feat_studiotest/guard_test.cpp) |
| test_reasoning_is_redacted_and_released_before_the_reply_it_led_to | already covered by guard_reasoning_is_redacted_and_released_before_the_reply_it_led_to (feat_studiotest/guard_test.cpp) |
| test_what_a_subagent_says_and_thinks_gets_the_content_rules | already covered by guard_what_a_subagent_says_and_thinks_gets_the_content_rules (feat_studiotest/guard_test.cpp) |
| test_a_flow_variable_in_the_trace_gets_the_content_rules | already covered by guard_a_flow_variable_in_the_trace_gets_the_content_rules (feat_studiotest/guard_test.cpp) |
| test_side_text_passes_untouched_when_no_output_rule_is_on | already covered by guard_side_text_passes_untouched_when_no_output_rule_is_on (feat_studiotest/guard_test.cpp) |
| test_side_text_skips_the_reply_shape_rules | already covered by guard_side_text_skips_the_reply_shape_rules (feat_studiotest/guardrails_test.cpp) |
| test_tool_injection_is_wrapped_for_the_model_with_the_seam | not verified per assertion |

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
| test_a_bare_line_feed_never_reaches_the_location_header | FAILING: redirect_ported_a_bare_line_feed_never_reaches_the_location_header (tls/redirect_ported_test.cpp). C++ https_base strips its host argument (py_strip), so https_base("", "[::1]\n", 8443) is accepted; Python checks the argument as given. Through the server the header is stripped first in both, so this is a function-level difference. Same file, redirect_ported_port_suffix_must_be_digits (FAILING, real bug): C++ never checks what follows the host name, so "Host: host:abc" gets a 308 where Python answers 400 |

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
| test_classify | not verified per assertion |
| test_ltx25_recipe | not verified per assertion |
| test_classify_leaves_others_alone | not verified per assertion |
| test_local_models_resolve_companions | not verified per assertion |
| test_bundle_status | not verified per assertion |
| test_request_validation | already covered by customtool_http_request_validation (helperkit/customtool_test.cpp) |
| test_request_rounding_and_defaults | not verified per assertion |
| test_sdcpp_args | not verified per assertion |
| test_webm_info_and_poster | not verified per assertion |
| test_job_runs_stores_per_user_and_frees_memory | not verified per assertion |
| test_one_job_per_account_cancel_and_quota | not verified per assertion |
| test_errors_no_model_and_no_i2v | not verified per assertion |
| test_retention_purges_rows_and_files | not verified per assertion |
| test_process_exits_after_job_on_cancel_and_on_error | not verified per assertion |
| test_child_env_has_no_secrets | not verified per assertion |
| test_feature_policy | not verified per assertion |
| test_unsafe_weights_refused | not verified per assertion |
| test_avi_to_webm_and_wav | not verified per assertion |

### tests/unit/test_workspace.py
C++ files citing it: feat_workspace/engine_test.cpp feat_workspace/compat_test.cpp

| Python test | C++ |
|---|---|
| test_project_crud_and_isolation | already covered by ws_project_crud_and_isolation (feat_workspace/engine_test.cpp) |
| test_validate_cwd | already covered by ws_validate_cwd (feat_workspace/engine_test.cpp) |
| test_secrets_are_refused | already covered by ws_secrets_are_refused (feat_workspace/engine_test.cpp) |
| test_ordinary_facts_pass | not verified per assertion |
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
| test_feature_tools_prompt_and_project | not verified per assertion |
| test_feature_hooks_skip_published_runs | not verified per assertion |
| test_feature_without_seams | not verified per assertion |

### tests/unit/test_workspace_agent.py
C++ files citing it: feat_workspace/agent_test.cpp

| Python test | C++ |
|---|---|
| test_system_prompt_has_project_memory_and_skills | not verified per assertion |
| test_memory_save_asks_unless_auto_memory | not verified per assertion |
| test_pre_tool_hook_blocks_and_post_tool_runs | not verified per assertion |
| test_session_hooks_run_around_a_turn | not verified per assertion |

## tests/ui

### tests/ui/test_ui_actions.py

| Python test | C++ |
|---|---|
| test_settings_and_studio_tab | not ported |

### tests/ui/test_ui_admin.py

| Python test | C++ |
|---|---|
| test_admin_manages_invitations_roles_quotas_and_disabling | not ported |
| test_ordinary_user_has_no_admin_access | not ported |
| test_account_section_enrols_totp_and_changes_password | not ported |
| test_admin_and_account_render_without_console_errors | not ported |
| test_local_mode_explains_and_does_not_call_the_admin_api | not ported |

### tests/ui/test_ui_agent_entry.py

| Python test | C++ |
|---|---|
| test_docked_panel_map_details_views_and_resize | not ported |
| test_phone_sheet_dark | not ported |
| test_role_user_sees_talk_only | not ported |
| test_stored_conversation_with_live_activity | not ported |

### tests/ui/test_ui_api.py

| Python test | C++ |
|---|---|
| test_create_key_use_it_and_see_it_in_the_log | ported: ui_suite/small_pages_test.cpp test_create_key_use_it_and_see_it_in_the_log |
| test_every_tab_renders | ported: ui_suite/small_pages_test.cpp test_every_tab_renders_390_844_dark, test_every_tab_renders_1280_800_dark |

### tests/ui/test_ui_appupdate.py

| Python test | C++ |
|---|---|
| test_section_check_and_offer | not ported |
| test_feed_html_is_inert | not ported |
| test_dot_skip_and_critical | not ported |
| test_not_set_up | not ported |

### tests/ui/test_ui_appx.py

| Python test | C++ |
|---|---|
| test_rail_more_sheet_without_overflow | not ported |
| test_customize_pin_persists | not ported |
| test_theme_presets_and_custom_accent | not ported |
| test_language_switch_and_rtl | not ported |
| test_tour_keyboard_and_dismissal | not ported |
| test_splash_variants_skip_and_reduced_motion | not ported |
| test_service_worker_and_offline_page | not ported |

### tests/ui/test_ui_chat.py

| Python test | C++ |
|---|---|
| test_edit_creates_a_branch_that_survives_reload | not ported |
| test_sidebar_pin_folder_tags_archive_and_filters | not ported |
| test_temporary_chat_is_not_stored | not ported |
| test_stop_then_continue_appends_to_the_same_reply | not ported |
| test_advanced_options_reach_the_backend | not ported |
| test_attached_csv_reaches_the_prompt | not ported |
| test_code_preview_button_and_share_html | not ported |
| test_media_controls_voice_read_aloud_and_image | not ported |
| test_no_console_errors | not ported |

### tests/ui/test_ui_chat_audio.py

| Python test | C++ |
|---|---|
| test_attach_wav_send_player_and_reply | not ported |
| test_recorder_with_fake_stream_attach_cancel_and_cap | not ported |

### tests/ui/test_ui_chat_commands.py

| Python test | C++ |
|---|---|
| test_custom_command_in_slash_menu_and_sent | ported: ui_suite/small_pages_test.cpp test_custom_command_in_slash_menu_and_sent |

### tests/ui/test_ui_chatx.py

| Python test | C++ |
|---|---|
| test_canvas_sandbox_and_renderers | not ported (uses tests/ui/chatx_host.html as a host page) |
| test_prompt_library_from_host | not ported (uses tests/ui/chatx_host.html as a host page) |
| test_compare_and_council | not ported (uses tests/ui/chatx_host.html as a host page) |
| test_prompt_variable_parsing | not ported (uses tests/ui/chatx_host.html as a host page) |

### tests/ui/test_ui_code.py

| Python test | C++ |
|---|---|
| test_code_page_folder_picker_and_cwd | not ported |
| test_embed_agent_chat_and_release | not ported |
| test_server_mode_user_has_no_code_and_talks_to_shared_agent | not ported |

### tests/ui/test_ui_create.py

| Python test | C++ |
|---|---|
| test_generate_view_reuse_delete | not ported |
| test_setup_card_when_nothing_is_ready | not ported |
| test_model_picker_groups_families | not ported |

### tests/ui/test_ui_create_audio.py

| Python test | C++ |
|---|---|
| test_audio_tab | not ported (music tab moves to acestep.cpp; TTS / voice parts dropped) |

### tests/ui/test_ui_create_threed.py

| Python test | C++ |
|---|---|
| test_make_view_download_delete | dropped: 3-D generation removed (NOPY.md); the page must not offer it |
| test_setup_card_for_admin | dropped: 3-D generation removed (NOPY.md); the page must not offer it |

### tests/ui/test_ui_create_video.py

| Python test | C++ |
|---|---|
| test_generate_play_first_frame_delete | not ported |
| test_setup_card_when_nothing_is_ready | not ported |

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
| test_build_save_reload_and_run_a_flow | not ported |
| test_phone_width_uses_list_and_form | not ported |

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
| test_section_install_and_remove | not ported |
| test_source_build_says_not_enforced | not ported |

### tests/ui/test_ui_mcpx.py

| Python test | C++ |
|---|---|
| test_mcpx_section | not ported |

### tests/ui/test_ui_media.py

| Python test | C++ |
|---|---|
| test_media_module_settings_and_models | not ported |

### tests/ui/test_ui_modelsx.py

| Python test | C++ |
|---|---|
| test_tabs_render | not ported |
| test_fit_calculator_and_notes | not ported |
| test_arena_battle_and_vote | not ported |

### tests/ui/test_ui_projects.py

| Python test | C++ |
|---|---|
| test_projects_page | ported: ui_suite/pages2_test.cpp test_projects_page_1280, _390 (deliberate: accepts #/code/<id> as well as #/chat/<id>; static/js now opens the Code route) |
| test_memory_settings | ported: ui_suite/pages2_test.cpp test_memory_settings_1280, _390 |

### tests/ui/test_ui_publish.py

| Python test | C++ |
|---|---|
| test_publish_tab_key_and_hosted_page | not ported |
| test_widget_on_an_allowed_origin | not ported |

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
| test_settings_section | not ported |
| test_approval_card_for_a_management_tool_in_the_code_page | not ported |

### tests/ui/test_ui_smoke.py

| Python test | C++ |
|---|---|
| test_every_page_renders_without_console_errors | ported: ui_suite/smoke_test.cpp test_every_page_renders_without_console_errors_{1280_800_light,1280_800_dark,390_844_light,390_844_dark} |
| test_chat_streams_a_reply_and_each_chat_keeps_its_model | ported: ui_suite/smoke_test.cpp test_chat_streams_a_reply_and_each_chat_keeps_its_model |
| test_server_mode_login_roles_and_logout | ported: ui_suite/smoke_test.cpp test_server_mode_login_roles_and_logout |

### tests/ui/test_ui_studiotest.py

| Python test | C++ |
|---|---|
| test_test_pane_trace_case_and_suite_run | not ported |
| test_guardrails_environments_insights_and_templates | not ported |
| test_phone_width | not ported |

### tests/ui/test_ui_workbench.py

| Python test | C++ |
|---|---|
| test_workbench_tree_diff_review_terminal | not ported |
| test_workbench_phone_width | not ported |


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
