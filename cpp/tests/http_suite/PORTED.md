# HTTP suites: Python test → C++ test

Ports of `tests/security/`, `tests/integration/` and `tests/deploy/` to C++ tests that drive the real `astrala-server`
binary (harness: `cpp/tests/http_suite/kit/`, guide: `kit/PORTING.md`; registration: `cpp/src/http_suite/CMakeLists.txt`).
The top-level `tests/*.py` files are not tests but the harness and fakes (`harness.py`, `client.py`, `helpers.py`,
`conftest.py`, `fakes.py`, `fake_openai_server.py`, `mock_oidc.py`, `fake_mcp_stdio.py`, `fake_sd_video.py`,
`fake_audiogen_engine.py`, `appupdate_fake_feed.py`, `engines_fake_index.py`); they are ported as the kit and the
`astrala-fake-*` / `astrala-mock-oidc` programs. `fake_threed_engine.py` is dropped with 3-D generation;
`ui_common.py` / `ui_screens.py` belong to builder tests-unit (kit/ui.* stays, it skips without the CDP library).

Origin: the ports and the kit were taken from the commit tagged `engine-conversion-snapshot`
(`cpp/tests/conformance/`, `cpp/tests/kit/`, `cpp/tests/testkit/`) and adapted to this tree (paths, target names,
the interpreter profile API without Python roots); `integration/test_videogen_server` is new.

Run: `ctest -L http_suite` (or `-L security`, `-L integration`, `-L deploy`); one file:
`<build>/src/http_suite/http_<group>_test_<name> [-k substring] [--list] [--junit out.xml]`.
`ASTRALA_SERVER_BIN` overrides the server binary (default: `<build>/src/server/astrala-server`).

Status words: **ported** = same name, same assertions (the run result is in the last column of the summary);
**(skips)** = the C++ test exists under the same name and skips with the reason shown; **dropped** = no C++ test.

| Python test | C++ test (ctest name :: test) | Status |
|---|---|---|
| security/test_appupdate.py::test_config_never_reads_the_settings_store | security.test_appupdate :: test_config_never_reads_the_settings_store | ported — passes |
| security/test_appupdate.py::test_settings_routes_cannot_set_the_feed | security.test_appupdate :: test_settings_routes_cannot_set_the_feed | ported — passes |
| security/test_appupdate.py::test_loopback_seam_refuses_redirects | security.test_appupdate :: test_loopback_seam_refuses_redirects | ported — passes |
| security/test_appupdate.py::test_loopback_seam_caps_size | security.test_appupdate :: test_loopback_seam_caps_size | ported — passes |
| security/test_appupdate.py::test_loopback_only_from_environment_and_never_bundled | security.test_appupdate :: test_loopback_only_from_environment_and_never_bundled | ported — passes |
| security/test_appupdate.py::test_public_fetch_and_headers | security.test_appupdate :: test_public_fetch_and_headers | ported — skips |
| security/test_appupdate.py::test_public_redirects_refused | security.test_appupdate :: test_public_redirects_refused | ported — skips |
| security/test_appupdate.py::test_private_addresses_refused | security.test_appupdate :: test_private_addresses_refused | ported — passes (one case skips) |
| security/test_appupdate.py::test_unsigned_or_foreign_feed_offers_nothing | security.test_appupdate :: test_unsigned_or_foreign_feed_offers_nothing | ported — passes |
| security/test_auth.py::test_parallel_attempts_cannot_exceed_the_lockout | security.test_auth :: test_parallel_attempts_cannot_exceed_the_lockout | ported — passes |
| security/test_auth.py::test_a_successful_sign_in_gives_its_slot_back | security.test_auth :: test_a_successful_sign_in_gives_its_slot_back | ported — passes |
| security/test_auth.py::test_rate_limiter_is_atomic_and_releasable | security.test_auth :: test_rate_limiter_is_atomic_and_releasable | ported — passes |
| security/test_auth.py::test_one_authenticator_code_signs_in_once_even_in_parallel | security.test_auth :: test_one_authenticator_code_signs_in_once_even_in_parallel | ported — passes |
| security/test_auth.py::test_reauthentication_attempts_are_bounded_in_parallel | security.test_auth :: test_reauthentication_attempts_are_bounded_in_parallel | ported — passes |
| security/test_auth.py::test_sso_redirect_does_not_reveal_account_state | security.test_auth :: test_sso_redirect_does_not_reveal_account_state | ported — passes |
| security/test_auth.py::test_sso_redirect_does_not_say_which_check_failed | security.test_auth :: test_sso_redirect_does_not_say_which_check_failed | ported — passes |
| security/test_auth.py::test_public_sso_codes_are_a_closed_set | security.test_auth :: test_public_sso_codes_are_a_closed_set | ported — passes |
| security/test_auth.py::test_provider_id_cannot_forge_log_lines | security.test_auth :: test_provider_id_cannot_forge_log_lines | ported — passes |
| security/test_auth.py::test_squatted_address_goes_to_the_proven_owner_without_a_merge | security.test_auth :: test_squatted_address_goes_to_the_proven_owner_without_a_merge | ported — passes |
| security/test_auth.py::test_an_unverified_administrator_is_never_set_aside | security.test_auth :: test_an_unverified_administrator_is_never_set_aside | ported — passes |
| security/test_auth.py::test_an_administrator_can_vouch_for_an_address | security.test_auth :: test_an_administrator_can_vouch_for_an_address | ported — passes |
| security/test_auth.py::test_jwks_without_issuer_is_a_config_error | security.test_auth :: test_jwks_without_issuer_is_a_config_error | ported — passes |
| security/test_auth.py::test_issuerless_id_token_provider_never_starts_a_sign_in | security.test_auth :: test_issuerless_id_token_provider_never_starts_a_sign_in | ported — passes |
| security/test_auth.py::test_personal_microsoft_account_address_is_not_trusted | security.test_auth :: test_personal_microsoft_account_address_is_not_trusted | ported — passes |
| security/test_auth.py::test_set_aside_frees_the_address_and_keeps_it_readable | security.test_auth :: test_set_aside_frees_the_address_and_keeps_it_readable | ported — passes |
| security/test_auth.py::test_loggable_escapes_everything_unprintable | security.test_auth :: test_loggable_escapes_everything_unprintable | ported — passes |
| security/test_auth.py::test_selfcheck_flags_secret_files_others_can_read | security.test_auth :: test_selfcheck_flags_secret_files_others_can_read | ported — passes |
| security/test_findings.py::test_import_refuses_agent_that_is_not_an_object | security.test_findings :: test_import_refuses_agent_that_is_not_an_object | ported — passes |
| security/test_findings.py::test_knowledge_url_source_is_guarded | security.test_findings :: test_knowledge_url_source_is_guarded | ported — passes |
| security/test_findings.py::test_knowledge_url_redirect_to_loopback_is_refused | security.test_findings :: test_knowledge_url_redirect_to_loopback_is_refused | ported — passes |
| security/test_findings.py::test_runaway_topic_patterns_are_refused | security.test_findings :: test_runaway_topic_patterns_are_refused | ported — passes |
| security/test_findings.py::test_ordinary_topic_patterns_still_match_and_are_time_bounded | security.test_findings :: test_ordinary_topic_patterns_still_match_and_are_time_bounded | ported — passes |
| security/test_findings.py::test_allow_rule_does_not_cover_shell_code_forms | security.test_findings :: test_allow_rule_does_not_cover_shell_code_forms | ported — passes |
| security/test_findings.py::test_allow_rule_still_covers_the_plain_command | security.test_findings :: test_allow_rule_still_covers_the_plain_command | ported — passes |
| security/test_findings.py::test_shared_agent_policy_is_the_intersection | security.test_findings :: test_shared_agent_policy_is_the_intersection | ported — passes |
| security/test_findings.py::test_safe_fetch_asks_for_uncompressed_bodies | security.test_findings :: test_safe_fetch_asks_for_uncompressed_bodies | ported — passes |
| security/test_findings.py::test_body_limit_declared_and_streamed | security.test_findings :: test_body_limit_declared_and_streamed | ported — passes |
| security/test_findings.py::test_server_mode_refuses_network_without_tls_or_proxy | security.test_findings :: test_server_mode_refuses_network_without_tls_or_proxy | ported — passes |
| security/test_findings.py::test_server_mode_refuses_wildcard_trusted_proxies | security.test_findings :: test_server_mode_refuses_wildcard_trusted_proxies | ported — passes |
| security/test_findings.py::test_selfcheck_flags_risky_role_grants_and_loose_files | security.test_findings :: test_selfcheck_flags_risky_role_grants_and_loose_files | ported — passes |
| security/test_findings.py::test_weak_local_token_is_fatal | security.test_findings :: test_weak_local_token_is_fatal | ported — passes |
| security/test_findings.py::test_read_tools_and_mentions_leave_the_data_folder_alone | security.test_findings :: test_read_tools_and_mentions_leave_the_data_folder_alone | ported — skips |
| security/test_https_sessions.py::test_plain_http_page_loads_are_redirected_to_https | security.test_https_sessions :: test_plain_http_page_loads_are_redirected_to_https | ported — passes |
| security/test_https_sessions.py::test_plain_http_never_reaches_the_app_even_with_a_valid_session | security.test_https_sessions :: test_plain_http_never_reaches_the_app_even_with_a_valid_session | ported — passes |
| security/test_https_sessions.py::test_https_through_the_proxy_gets_secure_host_cookies_and_hsts | security.test_https_sessions :: test_https_through_the_proxy_gets_secure_host_cookies_and_hsts | ported — passes |
| security/test_https_sessions.py::test_health_checks_without_the_header_still_work | security.test_https_sessions :: test_health_checks_without_the_header_still_work | ported — passes |
| security/test_https_sessions.py::test_the_forwarded_header_is_ignored_from_an_untrusted_peer | security.test_https_sessions :: test_the_forwarded_header_is_ignored_from_an_untrusted_peer | ported — passes |
| security/test_https_sessions.py::test_a_local_client_cannot_dodge_the_sign_in_throttle_with_forged_addresses | security.test_https_sessions :: test_a_local_client_cannot_dodge_the_sign_in_throttle_with_forged_addresses | ported — passes |
| security/test_https_sessions.py::test_the_page_learns_the_idle_timeout_and_polling_is_answered | security.test_https_sessions :: test_the_page_learns_the_idle_timeout_and_polling_is_answered | ported — passes |
| security/test_license.py::test_unknown_key_and_algorithm_confusion | security.test_license :: test_unknown_key_and_algorithm_confusion | ported — passes |
| security/test_license.py::test_key_file_accepts_p256_spki_only | security.test_license :: test_key_file_accepts_p256_spki_only | ported — passes |
| security/test_license.py::test_env_overrides_ignored_when_bundled | security.test_license :: test_env_overrides_ignored_when_bundled | ported — passes |
| security/test_license.py::test_sources_never_read_settings | security.test_license :: test_sources_never_read_settings | ported — passes |
| security/test_license.py::test_gate_allow_list_pure | security.test_license :: test_gate_allow_list_pure | ported — passes |
| security/test_license.py::test_no_path_normalisation_bypass | security.test_license :: test_no_path_normalisation_bypass | ported — passes |
| security/test_license.py::test_settings_routes_cannot_change_keys_or_switch | security.test_license :: test_settings_routes_cannot_change_keys_or_switch | ported — passes |
| security/test_license.py::test_planted_html_in_licence_is_inert | security.test_license :: test_planted_html_in_licence_is_inert | ported — skips |
| security/test_markdown.py::test_markdown_inline_output_has_only_known_attributes | security.test_markdown :: test_markdown_inline_output_has_only_known_attributes | ported — passes |
| security/test_model_safety.py::test_file_kinds | security.test_model_safety :: test_file_kinds | ported — passes |
| security/test_model_safety.py::test_clean_folder_passes | security.test_model_safety :: test_clean_folder_passes | ported — passes |
| security/test_model_safety.py::test_strict_refuses_pickle_code_and_remote_code | security.test_model_safety :: test_strict_refuses_pickle_code_and_remote_code | ported — passes |
| security/test_model_safety.py::test_mlx_mode_tolerates_inert_leftovers_but_not_pickles_or_model_file | security.test_model_safety :: test_mlx_mode_tolerates_inert_leftovers_but_not_pickles_or_model_file | ported — skips |
| security/test_model_safety.py::test_single_files | security.test_model_safety :: test_single_files | ported — passes |
| security/test_model_safety.py::test_pickles_raise_while_loading_and_only_there | security.test_model_safety :: test_pickles_raise_while_loading_and_only_there | ported — skips |
| security/test_model_safety.py::test_numpy_pickle_is_refused_while_loading | security.test_model_safety :: test_numpy_pickle_is_refused_while_loading | ported — skips |
| security/test_model_safety.py::test_remote_code_loader_of_transformers_is_off | security.test_model_safety :: test_remote_code_loader_of_transformers_is_off | ported — skips |
| security/test_model_safety.py::test_mlx_loaders_refuse_a_folder_that_ships_code_as_its_architecture | security.test_model_safety :: test_mlx_loaders_refuse_a_folder_that_ships_code_as_its_architecture | ported — skips |
| security/test_model_safety.py::test_no_astrala_code_asks_for_remote_code_or_unpickles_models | security.test_model_safety :: test_no_astrala_code_asks_for_remote_code_or_unpickles_models | ported — passes |
| security/test_model_safety.py::test_downloads_never_fetch_pickles_or_code | security.test_model_safety :: test_downloads_never_fetch_pickles_or_code | ported — passes |
| security/test_model_safety.py::test_image_engine_only_gets_safe_weight_files | security.test_model_safety :: test_image_engine_only_gets_safe_weight_files | ported — passes |
| security/test_model_safety.py::test_child_environment_is_hardened | security.test_model_safety :: test_child_environment_is_hardened | ported — passes |
| security/test_pentest.py::test_pt1_redacted_access_lines_are_still_written | security.test_pentest :: test_pt1_redacted_access_lines_are_still_written | ported — passes |
| security/test_pentest.py::test_pt2_bad_input_is_not_a_server_error | security.test_pentest :: test_pt2_bad_input_is_not_a_server_error | ported — passes |
| security/test_pentest.py::test_pt2_bad_model_ids_are_not_a_server_error | security.test_pentest :: test_pt2_bad_model_ids_are_not_a_server_error | ported — passes |
| security/test_pentest.py::test_pt3_upload_location_is_shown_to_admins_only | security.test_pentest :: test_pt3_upload_location_is_shown_to_admins_only | ported — passes |
| security/test_pentest.py::test_pt4_other_sites_cannot_call_the_app_api | security.test_pentest :: test_pt4_other_sites_cannot_call_the_app_api | ported — passes |
| security/test_round5_authz.py::test_guardrail_baseline_newest_message | security.test_round5_authz :: test_guardrail_baseline_newest_message | ported — passes |
| security/test_round5_authz.py::test_guardrail_blocked_phrase_in_an_earlier_turn_api_chat | security.test_round5_authz :: test_guardrail_blocked_phrase_in_an_earlier_turn_api_chat | ported — passes |
| security/test_round5_authz.py::test_guardrail_continue_is_checked | security.test_round5_authz :: test_guardrail_continue_is_checked | ported — passes |
| security/test_round5_authz.py::test_guardrail_parts_list_attached_file_and_other_carriers | security.test_round5_authz :: test_guardrail_parts_list_attached_file_and_other_carriers | ported — passes |
| security/test_round5_authz.py::test_guardrail_refused_turn_does_not_poison_the_chat | security.test_round5_authz :: test_guardrail_refused_turn_does_not_poison_the_chat | ported — passes |
| security/test_round5_authz.py::test_guardrail_published_channels | security.test_round5_authz :: test_guardrail_published_channels | ported — passes |
| security/test_round5_authz.py::test_guardrail_unit_split_content | security.test_round5_authz :: test_guardrail_unit_split_content | ported — skips |
| security/test_round5_authz.py::test_solution_import_new_agent_is_vetted | security.test_round5_authz :: test_solution_import_new_agent_is_vetted | ported — passes |
| security/test_round5_authz.py::test_solution_import_replace_is_vetted | security.test_round5_authz :: test_solution_import_replace_is_vetted | ported — passes |
| security/test_round5_authz.py::test_solution_import_custom_tools_need_the_right_to_author_code | security.test_round5_authz :: test_solution_import_custom_tools_need_the_right_to_author_code | ported — passes |
| security/test_round5_authz.py::test_chat_file_knowledge_cannot_be_adopted | security.test_round5_authz :: test_chat_file_knowledge_cannot_be_adopted | ported — passes |
| security/test_round5_authz.py::test_fresh_knowledge_base_belongs_to_its_creator | security.test_round5_authz :: test_fresh_knowledge_base_belongs_to_its_creator | ported — passes |
| security/test_round5_authz.py::test_mcp_ask_agent_applies_guardrails | security.test_round5_authz :: test_mcp_ask_agent_applies_guardrails | ported — passes |
| security/test_round5_authz.py::test_mcp_ask_agent_honours_account_quota_and_key_models | security.test_round5_authz :: test_mcp_ask_agent_honours_account_quota_and_key_models | ported — passes |
| security/test_round5_authz.py::test_mcp_is_its_own_key_surface | security.test_round5_authz :: test_mcp_is_its_own_key_surface | ported — passes |
| security/test_round5_authz.py::test_surface_of_and_surface_list | security.test_round5_authz :: test_surface_of_and_surface_list | ported — skips |
| security/test_round5_authz.py::test_webhook_token_is_redacted | security.test_round5_authz :: test_webhook_token_is_redacted | ported — skips |
| security/test_round5_authz.py::test_moderation_covers_the_history_and_is_cached | security.test_round5_authz :: test_moderation_covers_the_history_and_is_cached | ported — skips |
| security/test_round5_authz.py::test_redaction_and_refused_pairs_across_the_history | security.test_round5_authz :: test_redaction_and_refused_pairs_across_the_history | ported — skips |
| security/test_round5_authz.py::test_padding_does_not_hide_a_request | security.test_round5_authz :: test_padding_does_not_hide_a_request | ported — skips |
| security/test_round5_authz.py::test_mcp_quota_survives_deleted_reply_rows | security.test_round5_authz :: test_mcp_quota_survives_deleted_reply_rows | ported — passes |
| security/test_round5_exec.py::test_exec1_trigger_run_has_no_host_tools_local_mode | security.test_round5_exec :: test_exec1_trigger_run_has_no_host_tools_local_mode | ported — skips |
| security/test_round5_exec.py::test_exec1_trigger_policy_admin_owner_server_mode | security.test_round5_exec :: test_exec1_trigger_policy_admin_owner_server_mode | ported — skips |
| security/test_round5_exec.py::test_exec1_host_tool_only_by_explicit_grant_of_admin_or_owner | security.test_round5_exec :: test_exec1_host_tool_only_by_explicit_grant_of_admin_or_owner | ported — skips |
| security/test_round5_exec.py::test_exec1_trigger_tools_storage_cannot_be_confused_with_actions | security.test_round5_exec :: test_exec1_trigger_tools_storage_cannot_be_confused_with_actions | ported — passes |
| security/test_round5_exec.py::test_exec2_browser_refuses_own_listener_in_local_mode | security.test_round5_exec :: test_exec2_browser_refuses_own_listener_in_local_mode | ported — skips |
| security/test_round5_exec.py::test_exec2_browser_checks_redirects_and_subrequests_in_local_mode | security.test_round5_exec :: test_exec2_browser_checks_redirects_and_subrequests_in_local_mode | ported — skips |
| security/test_round5_exec.py::test_exec2_browser_keeps_chromium_sandbox | security.test_round5_exec :: test_exec2_browser_keeps_chromium_sandbox | ported — passes |
| security/test_round5_exec.py::test_exec2_browser_open_asks_in_every_mode_and_is_not_in_plan | security.test_round5_exec :: test_exec2_browser_open_asks_in_every_mode_and_is_not_in_plan | ported — skips |
| security/test_round5_exec.py::test_net509_server_mode_needs_the_admin_switch_for_the_browser | security.test_round5_exec :: test_net509_server_mode_needs_the_admin_switch_for_the_browser | ported — skips |
| security/test_round5_exec.py::test_exec10_screenshot_and_clipboard_ask_every_time | security.test_round5_exec :: test_exec10_screenshot_and_clipboard_ask_every_time | ported — skips |
| security/test_round5_exec.py::test_exec3_profile_is_deny_by_default | security.test_round5_exec :: test_exec3_profile_is_deny_by_default | ported — passes |
| security/test_round5_exec.py::test_exec3_cannot_signal_other_processes | security.test_round5_exec :: test_exec3_cannot_signal_other_processes | ported — passes |
| security/test_round5_exec.py::test_exec3_no_mach_services_no_ttys_no_tmp_no_procargs | security.test_round5_exec :: test_exec3_no_mach_services_no_ttys_no_tmp_no_procargs | ported — passes |
| security/test_round5_exec.py::test_exec3_data_folder_and_home_stay_unreadable_and_analysis_still_works | security.test_round5_exec :: test_exec3_data_folder_and_home_stay_unreadable_and_analysis_still_works | ported — passes |
| security/test_round5_exec.py::test_exec3_total_size_of_the_job_folder_is_capped | security.test_round5_exec :: test_exec3_total_size_of_the_job_folder_is_capped | ported — skips |
| security/test_round5_exec.py::test_exec4_git_driver_whose_name_contains_an_equals_sign | security.test_round5_exec :: test_exec4_git_driver_whose_name_contains_an_equals_sign | ported — passes |
| security/test_round5_exec.py::test_exec4_git_never_runs_a_nested_repositorys_config | security.test_round5_exec :: test_exec4_git_never_runs_a_nested_repositorys_config | ported — passes |
| security/test_round5_exec.py::test_exec11_git_output_is_read_up_to_the_cap_and_git_is_stopped | security.test_round5_exec :: test_exec11_git_output_is_read_up_to_the_cap_and_git_is_stopped | ported — passes |
| security/test_round5_exec.py::test_exec11_review_mode_line_budget | security.test_round5_exec :: test_exec11_review_mode_line_budget | ported — passes |
| security/test_round5_exec.py::test_exec5_narrow_policy | security.test_round5_exec :: test_exec5_narrow_policy | ported — passes |
| security/test_round5_exec.py::test_exec5_ask_agent_callee_gets_only_what_both_policies_allow | security.test_round5_exec :: test_exec5_ask_agent_callee_gets_only_what_both_policies_allow | ported — skips |
| security/test_round5_exec.py::test_exec5_flow_goto_agent_narrows_policy_and_mode | security.test_round5_exec :: test_exec5_flow_goto_agent_narrows_policy_and_mode | ported — passes |
| security/test_round5_exec.py::test_exec8_deny_rules_see_the_resolved_command | security.test_round5_exec :: test_exec8_deny_rules_see_the_resolved_command | ported — passes |
| security/test_round5_exec.py::test_exec8_run_command_and_terminal_enforce_it | security.test_round5_exec :: test_exec8_run_command_and_terminal_enforce_it | ported — passes |
| security/test_round5_exec.py::test_exec12_run_command_environment_has_no_credentials | security.test_round5_exec :: test_exec12_run_command_environment_has_no_credentials | ported — passes |
| security/test_round5_exec.py::test_exec9_folder_files_do_not_outrank_the_users_own | security.test_round5_exec :: test_exec9_folder_files_do_not_outrank_the_users_own | ported — skips |
| security/test_round5_exec.py::test_batch_csv_export_neutralises_formulas | security.test_round5_exec :: test_batch_csv_export_neutralises_formulas | ported — skips |
| security/test_round5_exec.py::test_net507_masking_catches_transformed_echoes | security.test_round5_exec :: test_net507_masking_catches_transformed_echoes | ported — passes |
| security/test_round5_exec.py::test_net508_response_body_is_capped_while_it_is_inflated | security.test_round5_exec :: test_net508_response_body_is_capped_while_it_is_inflated | ported — passes |
| security/test_round5_exec.py::test_net511_vault_key_is_created_once_atomically | security.test_round5_exec :: test_net511_vault_key_is_created_once_atomically | ported — passes |
| security/test_round5_exec.py::test_net510_deleting_an_account_removes_its_secrets | security.test_round5_exec :: test_net510_deleting_an_account_removes_its_secrets | ported — passes |
| security/test_round5_exec.py::test_exec1_webhook_run_cannot_list_or_read_host_files | security.test_round5_exec :: test_exec1_webhook_run_cannot_list_or_read_host_files | ported — passes |
| security/test_round5_exec.py::test_net506_signed_webhooks_have_a_timestamp_and_no_replay | security.test_round5_exec :: test_net506_signed_webhooks_have_a_timestamp_and_no_replay | ported — passes |
| security/test_round5_exec.py::test_net504_junk_cannot_lock_out_a_valid_sender | security.test_round5_exec :: test_net504_junk_cannot_lock_out_a_valid_sender | ported — passes |
| security/test_round5_exec.py::test_exec1_az59_host_preapproval_is_admin_only_and_triggers_follow_the_owners_role | security.test_round5_exec :: test_exec1_az59_host_preapproval_is_admin_only_and_triggers_follow_the_owners_role | ported — passes |
| security/test_round5_exec.py::test_net503_actions_on_a_deployment_connection_are_admin_only | security.test_round5_exec :: test_net503_actions_on_a_deployment_connection_are_admin_only | ported — passes |
| security/test_round5_exec.py::test_net504_limiter_uses_the_client_address_behind_a_proxy | security.test_round5_exec :: test_net504_limiter_uses_the_client_address_behind_a_proxy | ported — passes |
| security/test_round5_exec.py::test_az52_trigger_runs_count_against_the_owners_quota | security.test_round5_exec :: test_az52_trigger_runs_count_against_the_owners_quota | ported — passes |
| security/test_round5_exec.py::test_exec6_az51_runs_key_limits_and_what_a_key_started_run_may_do | security.test_round5_exec :: test_exec6_az51_runs_key_limits_and_what_a_key_started_run_may_do | ported — passes |
| security/test_round5_lead.py::test_exec8_deny_rule_matches_the_resolved_command | security.test_round5_lead :: test_exec8_deny_rule_matches_the_resolved_command | ported — passes |
| security/test_round5_lead.py::test_exec8_other_commands_are_not_denied | security.test_round5_lead :: test_exec8_other_commands_are_not_denied | ported — passes |
| security/test_round5_lead.py::test_exec8_brace_expansion_is_not_let_through | security.test_round5_lead :: test_exec8_brace_expansion_is_not_let_through | ported — passes |
| security/test_round5_supply.py::test_sup1_never_restored_names_are_compared_like_the_volume_does | security.test_round5_supply :: test_sup1_never_restored_names_are_compared_like_the_volume_does | ported — skips |
| security/test_round5_supply.py::test_sup1_names_that_differ_only_in_case_are_duplicates | security.test_round5_supply :: test_sup1_names_that_differ_only_in_case_are_duplicates (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/archive_test.cpp attacks_refused_with_python_messages (duplicate member fixtures) — skips |
| security/test_round5_supply.py::test_sup1_reviewers_crafted_archive_is_refused_and_backups_survive | security.test_round5_supply :: test_sup1_reviewers_crafted_archive_is_refused_and_backups_survive (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/archive_test.cpp attacks_refused_with_python_messages + hostile_archives_truncation_and_mutation_loop — skips |
| security/test_round5_supply.py::test_sup1_apply_refuses_a_staged_folder_that_is_the_backups_folder | security.test_round5_supply :: test_sup1_apply_refuses_a_staged_folder_that_is_the_backups_folder (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/archive_test.cpp restore_plan_refuses_guarded_destinations (partial; request filed) — skips |
| security/test_round5_supply.py::test_sup1_apply_protects_by_file_identity_not_by_name | security.test_round5_supply :: test_sup1_apply_protects_by_file_identity_not_by_name (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/archive_test.cpp restore_plan_refuses_guarded_destinations — skips |
| security/test_round5_supply.py::test_sup4_no_secrets_manifest_cannot_overwrite_hashes_keys_or_the_lock | security.test_round5_supply :: test_sup4_no_secrets_manifest_cannot_overwrite_hashes_keys_or_the_lock (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/archive_test.cpp python_plain_backup_restores_in_cpp_keeping_current_secrets (partial; request filed) — skips |
| security/test_round5_supply.py::test_sup4_preview_names_what_the_backup_installs | security.test_round5_supply :: test_sup4_preview_names_what_the_backup_installs (skips) | dropped: in-process test of the Python app — none - C++ unit test request filed — skips |
| security/test_round5_supply.py::test_sup4_automations_arrive_switched_off_on_request | security.test_round5_supply :: test_sup4_automations_arrive_switched_off_on_request (skips) | dropped: in-process test of the Python app — none - C++ unit test request filed — skips |
| security/test_round5_supply.py::test_sup6_no_secrets_backup_has_no_lock_hash_and_no_embedded_credentials | security.test_round5_supply :: test_sup6_no_secrets_backup_has_no_lock_hash_and_no_embedded_credentials (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/archive_test.cpp cpp_backup_contents_and_manifest, redact_test.cpp (partial; request filed) — skips |
| security/test_round5_supply.py::test_sup3_ledger_survives_every_deletion_the_account_can_do | security.test_round5_supply :: test_sup3_ledger_survives_every_deletion_the_account_can_do (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/archive_test.cpp delete_user_data_removes_only_that_account + feat_providers/misc_test.cpp usage_ledger_counts_and_prunes — skips |
| security/test_round5_supply.py::test_sup3_window_and_rows_older_than_the_ledger | security.test_round5_supply :: test_sup3_window_and_rows_older_than_the_ledger (skips) | dropped: in-process test of the Python app — cpp/tests/feat_providers/misc_test.cpp usage_ledger_counts_and_prunes (partial; request filed) — skips |
| security/test_round5_supply.py::test_sup3_image_quota_counts_deleted_images | security.test_round5_supply :: test_sup3_image_quota_counts_deleted_images (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/security_test.cpp g5_daily_quota_survives_deleting_images — skips |
| security/test_round5_supply.py::test_sup5_delete_my_data_keeps_audit_trails_and_removes_vault_secrets | security.test_round5_supply :: test_sup5_delete_my_data_keeps_audit_trails_and_removes_vault_secrets (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/archive_test.cpp delete_user_data_removes_only_that_account, export_user_only_own_data_matches_python (partial; request filed) — skips |
| security/test_round5_supply.py::test_sup2_render_is_bounded_in_size_time_and_memory | security.test_round5_supply :: test_sup2_render_is_bounded_in_size_time_and_memory (skips) | dropped: in-process test of the Python app — cpp/tests/feat_modelsx/template_test.cpp template_hostile_cases_match_python, template_limits_before_any_process — skips |
| security/test_round5_supply.py::test_sup2_runaway_template_is_killed | security.test_round5_supply :: test_sup2_runaway_template_is_killed (skips) | dropped: in-process test of the Python app — cpp/tests/feat_modelsx/template_test.cpp template_limits_before_any_process — skips |
| security/test_round5_supply.py::test_sup8_runtime_without_a_published_digest_is_not_installed | security.test_round5_supply :: test_sup8_runtime_without_a_published_digest_is_not_installed (skips) | dropped: in-process test of the Python app — none - C++ unit test request filed — skips |
| security/test_round5_supply.py::test_sup9_failed_conversion_keeps_the_earlier_one | security.test_round5_supply :: test_sup9_failed_conversion_keeps_the_earlier_one (skips) | dropped: in-process test of the Python app — none: MLX conversion is removed (NOPY.md); the Python test checked the converter only — skips |
| security/test_round5_supply.py::test_sup10_chained_links_that_leave_the_folder_are_refused | security.test_round5_supply :: test_sup10_chained_links_that_leave_the_folder_are_refused (skips) | dropped: in-process test of the Python app — cpp/tests/feat_appmgmt/archive_test.cpp archive_hostile_zip (chained links), archive_good_zip — skips |
| security/test_round5_supply.py::test_sup10_selected_runtime_program_must_live_in_its_own_folder | security.test_round5_supply :: test_sup10_selected_runtime_program_must_live_in_its_own_folder (skips) | dropped: in-process test of the Python app — none - C++ unit test request filed — skips |
| security/test_round5_supply.py::test_sup2_template_render_is_admin_only | security.test_round5_supply :: test_sup2_template_render_is_admin_only | ported — passes |
| security/test_round5_supply.py::test_sup7_image_engine_install_follows_the_update_policy | security.test_round5_supply :: test_sup7_image_engine_install_follows_the_update_policy | ported — passes |
| security/test_round5_supply.py::test_sup3_deleting_my_data_does_not_reset_the_token_quota | security.test_round5_supply :: test_sup3_deleting_my_data_does_not_reset_the_token_quota | ported — passes |
| security/test_round5_supply.py::test_az5_3_arena_battles_obey_the_quota_and_are_counted | security.test_round5_supply :: test_az5_3_arena_battles_obey_the_quota_and_are_counted | ported — passes |
| security/test_round5_supply.py::test_az5_8_delete_my_data_removes_vault_secrets_and_keeps_the_audit | security.test_round5_supply :: test_az5_8_delete_my_data_removes_vault_secrets_and_keeps_the_audit | ported — passes |
| security/test_round5_web.py::test_web5_1_is_own_listener_knows_every_spelling_of_this_machine | security.test_round5_web :: test_web5_1_is_own_listener_knows_every_spelling_of_this_machine (skips) | dropped: in-process test of the Python app — cpp/tests/netclient/address_test.cpp own_listener_knows_every_spelling_of_this_machine, this_machine_by_interface_address; cpp/tests/app/own_listener_test.cpp own_listener_registration_rules — skips |
| security/test_round5_web.py::test_web5_1_the_running_lan_listener_counts_without_registration | security.test_round5_web :: test_web5_1_the_running_lan_listener_counts_without_registration (skips) | dropped: in-process test of the Python app — cpp/tests/feat_publish/lan_registry_test.cpp lan_listener_is_an_own_listener_while_it_runs, lanserve_switch_declares_and_removes) PARAM_TEST(test_web5_1_web_fetch_refuses_the_apps_own_api, std::string, {{127.0.0.1, 127.0.0.1}, {localhost, localhost}, {0.0.0.0, — skips |
| security/test_round5_web.py::test_web5_1_web_fetch_refuses_the_apps_own_api | security.test_round5_web :: test_web5_1_web_fetch_refuses_the_apps_own_api | ported — skips |
| security/test_round5_web.py::test_web5_1_web_fetch_refuses_a_redirect_into_the_apps_own_api | security.test_round5_web :: test_web5_1_web_fetch_refuses_a_redirect_into_the_apps_own_api (skips) | dropped: in-process test of the Python app — cpp/tests/netclient/fetch_test.cpp redirect_to_private_or_forbidden_is_blocked, redirect_limit, local_mode_reaches_private_but_never_own_listeners — skips |
| security/test_round5_web.py::test_web5_1_the_address_really_reached_is_checked_too | security.test_round5_web :: test_web5_1_the_address_really_reached_is_checked_too (skips) | dropped: in-process test of the Python app — cpp/tests/netclient/fetch_test.cpp fetch_pins_the_resolved_address, rebinding_cannot_swap_the_address — skips |
| security/test_round5_web.py::test_web5_1_crawler_refuses_the_apps_own_api | security.test_round5_web :: test_web5_1_crawler_refuses_the_apps_own_api (skips) | dropped: in-process test of the Python app — cpp/tests/netclient/fetch_test.cpp local_mode_reaches_private_but_never_own_listeners; cpp/tests/app/own_listener_test.cpp guarded_clients_never_reach_the_servers_own_listener — skips |
| security/test_round5_web.py::test_web5_1_the_server_process_refuses_it_end_to_end | security.test_round5_web :: test_web5_1_the_server_process_refuses_it_end_to_end | ported — passes |
| security/test_round5_web.py::test_web5_2_configuring_the_lock_shares_the_unlock_limiter | security.test_round5_web :: test_web5_2_configuring_the_lock_shares_the_unlock_limiter (skips) | dropped: in-process test of the Python app — cpp/tests/feat_appmgmt/appx_test.cpp appx_lock_state_machine (partial; request filed) — skips |
| security/test_round5_web.py::test_web5_2_wrong_current_passphrase_counts_and_backs_off_when_unlocked | security.test_round5_web :: test_web5_2_wrong_current_passphrase_counts_and_backs_off_when_unlocked (skips) | dropped: in-process test of the Python app — cpp/tests/feat_appmgmt/appx_test.cpp appx_lock_state_machine (partial; request filed) — skips |
| security/test_round5_web.py::test_web5_2_only_status_and_unlock_are_open_while_locked | security.test_round5_web :: test_web5_2_only_status_and_unlock_are_open_while_locked (skips) | dropped: in-process test of the Python app — cpp/tests/feat_appmgmt/appx_test.cpp appx_lock_state_machine, appx_lock_unlock_ok_and_idle (partial; request filed) — skips |
| security/test_round5_web.py::test_web5_6_locked_app_refuses_the_owners_model_apis | security.test_round5_web :: test_web5_6_locked_app_refuses_the_owners_model_apis (skips) | dropped: in-process test of the Python app — live port test_web5_6_published_agents_keep_serving_while_the_owner_api_is_locked below (partial; request filed) — skips |
| security/test_round5_web.py::test_web5_6_web_key_exception_needs_a_key_that_verifies_and_the_route_publish_answers | security.test_round5_web :: test_web5_6_web_key_exception_needs_a_key_that_verifies_and_the_route_publish_answers (skips) | dropped: in-process test of the Python app — none - C++ unit test request filed (route table of the lock's web-key exception) — skips |
| security/test_round5_web.py::test_web5_3_refused_requests_from_nobody_are_not_logged | security.test_round5_web :: test_web5_3_refused_requests_from_nobody_are_not_logged (skips) | dropped: in-process test of the Python app — cpp/tests/feat_apicompat/routes_test.cpp nobody_is_refused_and_not_logged_and_big_anonymous_bodies_are_capped, request_log_keeps_no_secrets_or_prompts — skips |
| security/test_round5_web.py::test_web5_3_row_cap_prunes_the_oldest_first | security.test_round5_web :: test_web5_3_row_cap_prunes_the_oldest_first (skips) | dropped: in-process test of the Python app — none - C++ unit test request filed (api_requests row cap) — skips |
| security/test_round5_web.py::test_web5_4_metrics_csv_neutralises_formulas | security.test_round5_web :: test_web5_4_metrics_csv_neutralises_formulas (skips) | dropped: in-process test of the Python app — cpp/tests/feat_chats/units_test.cpp analytics_scope_and_csv — skips |
| security/test_round5_web.py::test_web5_4_live_export_route | security.test_round5_web :: test_web5_4_live_export_route | ported — passes |
| security/test_round5_web.py::test_web5_5_the_raw_shell_is_never_served_under_static | security.test_round5_web :: test_web5_5_the_raw_shell_is_never_served_under_static | ported — passes |
| security/test_round5_web.py::test_web5_5_other_static_files_are_untouched | security.test_round5_web :: test_web5_5_other_static_files_are_untouched | ported — passes |
| security/test_round5_web.py::test_web5_6_published_agents_keep_serving_while_the_owner_api_is_locked | security.test_round5_web :: test_web5_6_published_agents_keep_serving_while_the_owner_api_is_locked | ported — passes |
| security/test_round5_web.py::test_web5_3_live_refused_requests_add_no_rows | security.test_round5_web :: test_web5_3_live_refused_requests_add_no_rows | ported — passes |
| security/test_round6_agents.py::test_ag1_folder_info_runs_no_repository_filter | security.test_round6_agents :: test_ag1_folder_info_runs_no_repository_filter (skips) | dropped: in-process test of the Python app — cpp/tests/feat_workspace/security_test.cpp ws_ag1_folder_info_runs_no_repository_filter — skips |
| security/test_round6_agents.py::test_ag1_unhardened_exec_refused_for_other_commands | security.test_round6_agents :: test_ag1_unhardened_exec_refused_for_other_commands (skips) | dropped: in-process test of the Python app — none yet (requested from feat_workspace: gitops exec without the hardening flags refused for other commands) — skips |
| security/test_round6_agents.py::test_ag2_data_folder_other_letter_case | security.test_round6_agents :: test_ag2_data_folder_other_letter_case | ported — skips |
| security/test_round6_agents.py::test_ag2_data_folder_system_volumes_data | security.test_round6_agents :: test_ag2_data_folder_system_volumes_data | ported — skips |
| security/test_round6_agents.py::test_ag2_symlink_and_hardlinked_spelling | security.test_round6_agents :: test_ag2_symlink_and_hardlinked_spelling (skips) | dropped: in-process test of the Python app — cpp/tests/feat_agent/tools_test.cpp inside_any_by_identity_and_fails_closed (link into the data folder) — skips |
| security/test_round6_agents.py::test_ag2_picker_deny_list_other_spelling | security.test_round6_agents :: test_ag2_picker_deny_list_other_spelling | ported — skips |
| security/test_round6_agents.py::test_ag6_root_and_deny_list_refused | security.test_round6_agents :: test_ag6_root_and_deny_list_refused (skips) | dropped: in-process test of the Python app — cpp/tests/feat_workspace/security_test.cpp ws_ag2_ag6_working_folder_spellings — skips |
| security/test_round6_agents.py::test_ag2_fails_closed_when_unresolvable | security.test_round6_agents :: test_ag2_fails_closed_when_unresolvable (skips) | dropped: in-process test of the Python app — none yet (requested from feat_agent: inside_any(\/\\0bad\, {data}) is true) — skips |
| security/test_round6_agents.py::test_x3_gate_waits_then_stops | security.test_round6_agents :: test_x3_gate_waits_then_stops (skips) | dropped: in-process test of the Python app — cpp/tests/feat_studiotest/studiotest_test.cpp gate_waits_for_the_window_then_stops — skips |
| security/test_round6_agents.py::test_x3_gate_token_quota_stops | security.test_round6_agents :: test_x3_gate_token_quota_stops (skips) | dropped: in-process test of the Python app — cpp/tests/feat_studiotest/studiotest_test.cpp gate_token_quota_stops_and_local_mode_skips — skips |
| security/test_round6_agents.py::test_x3_quota_stop_passes_run_case | security.test_round6_agents :: test_x3_quota_stop_passes_run_case (skips) | dropped: in-process test of the Python app — cpp/tests/feat_studiotest/studiotest_test.cpp run_case_quota_stop_ends_the_run_other_errors_end_the_case — skips |
| security/test_round6_agents.py::test_ag5_kb_add_file_refuses_data_folder | security.test_round6_agents :: test_ag5_kb_add_file_refuses_data_folder (skips) | dropped: in-process test of the Python app — none yet (requested from feat_selftools: kb_add_file refuses <data>/config.json in any letter case before any route call) — skips |
| security/test_round6_agents.py::test_ag5_knowledge_refuses_data_folder_sources | security.test_round6_agents :: test_ag5_knowledge_refuses_data_folder_sources (skips) | dropped: in-process test of the Python app — cpp/tests/feat_knowledge/routes_test.cpp server_files_uploads_and_urls_follow_python_rules — skips |
| security/test_round6_agents.py::test_ag3_test_message_summary_names_the_message | security.test_round6_agents :: test_ag3_test_message_summary_names_the_message (skips) | dropped: in-process test of the Python app — none yet (requested from feat_selftools: the confirmation summary of astrala_test_message contains the message) — skips |
| security/test_round6_agents.py::test_ag7_validate_and_call_route_refuse_path_ids | security.test_round6_agents :: test_ag7_validate_and_call_route_refuse_path_ids (skips) | dropped: in-process test of the Python app — partly cpp/tests/feat_selftools/fixture_test.cpp validate_equals_python_on_hostile_arguments; call_route path refusals requested from feat_selftools — skips |
| security/test_round6_agents.py::test_ag4_sanitize_import | security.test_round6_agents :: test_ag4_sanitize_import (skips) | dropped: in-process test of the Python app — cpp/tests/feat_agent/studio_test.cpp sanitize_import_strips_grants) #undef COVERED_BY // ------------------------------------------------------------------------------------------ local-mode server  — skips |
| security/test_round6_agents.py::test_ag2_read_file_other_spellings_refused | security.test_round6_agents :: test_ag2_read_file_other_spellings_refused | ported — passes |
| security/test_round6_agents.py::test_ag6_run_cwd_rules | security.test_round6_agents :: test_ag6_run_cwd_rules | ported — passes |
| security/test_round6_agents.py::test_ag3_test_message_over_mcp_is_unattended | security.test_round6_agents :: test_ag3_test_message_over_mcp_is_unattended | ported — passes |
| security/test_round6_agents.py::test_ag8_key_cannot_touch_schedules_or_triggers_over_mcp | security.test_round6_agents :: test_ag8_key_cannot_touch_schedules_or_triggers_over_mcp | ported — passes |
| security/test_round6_agents.py::test_ag8_key_model_list_applies_to_test_message | security.test_round6_agents :: test_ag8_key_model_list_applies_to_test_message | ported — passes |
| security/test_round6_agents.py::test_x5_foreign_suite_and_run_ids_look_missing | security.test_round6_agents :: test_x5_foreign_suite_and_run_ids_look_missing | ported — passes |
| security/test_round6_agents.py::test_x3_suite_run_held_to_rate_limit | security.test_round6_agents :: test_x3_suite_run_held_to_rate_limit | ported — passes |
| security/test_round6_agents.py::test_ag4_import_over_http | security.test_round6_agents :: test_ag4_import_over_http | ported — passes |
| security/test_round6_agents.py::test_ag5_kb_source_route_refuses_data_folder | security.test_round6_agents :: test_ag5_kb_source_route_refuses_data_folder | ported — passes |
| security/test_round6_agents.py::test_ag6_ag7_management_tools_over_http | security.test_round6_agents :: test_ag6_ag7_management_tools_over_http | ported — passes |
| security/test_round6_generators.py::test_g1_audioin_normalize_refuses_without_decoding_everything | security.test_round6_generators :: test_g1_audioin_normalize_refuses_without_decoding_everything (skips) | dropped: in-process test of the Python app — cpp/tests/media/audio_test.cpp audio_audioin_normalize_python_cases, audio_duration_caps; cpp/tests/feat_audio3d/probe_test.cpp probe_cap_just_under_and_just_over — skips |
| security/test_round6_generators.py::test_g1_voice_reference_refuses_without_decoding_everything | security.test_round6_generators :: test_g1_voice_reference_refuses_without_decoding_everything (skips) | dropped: in-process test of the Python app — cpp/tests/media/audio_test.cpp audio_prepare_reference_python_cases, audio_duration_caps — skips |
| security/test_round6_generators.py::test_g1_transcription_is_capped | security.test_round6_generators :: test_g1_transcription_is_capped (skips) | dropped: in-process test of the Python app — cpp/tests/feat_apicompat/routes_test.cpp transcription_is_capped_charged_and_formatted, long_clips_are_decoded_only_in_the_child — skips |
| security/test_round6_generators.py::test_g1_memory_and_time_stay_bounded | security.test_round6_generators :: test_g1_memory_and_time_stay_bounded (skips) | dropped: in-process test of the Python app — cpp/tests/feat_audio3d/probe_test.cpp two_hour_silent_clip_does_not_grow_server_memory — skips |
| security/test_round6_generators.py::test_g1_chat_audio_parts_are_limited_per_request | security.test_round6_generators :: test_g1_chat_audio_parts_are_limited_per_request (skips) | dropped: in-process test of the Python app — cpp/tests/feat_apicompat/routes_test.cpp v1_input_audio_limits_and_transcripts — skips |
| security/test_round6_generators.py::test_g2_image_prompt_with_lora_tag_is_refused_and_stripped | security.test_round6_generators :: test_g2_image_prompt_with_lora_tag_is_refused_and_stripped (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/security_test.cpp g2_lora_tags_are_refused_in_requests_and_stripped_from_argv — skips |
| security/test_round6_generators.py::test_g2_video_prompt_with_lora_tag_is_refused_and_stripped | security.test_round6_generators :: test_g2_video_prompt_with_lora_tag_is_refused_and_stripped (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/security_test.cpp g2_lora_tags_are_refused_in_requests_and_stripped_from_argv (parse_video_request) — skips |
| security/test_round6_generators.py::test_g3_delete_my_data_removes_voice_recordings | security.test_round6_generators :: test_g3_delete_my_data_removes_voice_recordings (skips) | dropped: in-process test of the Python app — cpp/tests/feat_dataops/media_delete_test.cpp delete_my_data_removes_audio_voices_clips_models_and_chats — skips |
| security/test_round6_generators.py::test_g5_delete_my_data_keeps_video_and_3d_quota_ledgers | security.test_round6_generators :: test_g5_delete_my_data_keeps_video_and_3d_quota_ledgers (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/security_test.cpp g5_daily_quota_survives_deleting_images (video ledger; the 3D ledger after delete_user_data is requested from feat_dataops / feat_audio3d) — skips |
| security/test_round6_generators.py::test_g6_video_setup_passes_the_pinned_revision | security.test_round6_generators :: test_g6_video_setup_passes_the_pinned_revision (skips) | dropped: in-process test of the Python app — none yet (requested from feat_imagegen: POST /api/videogen/setup passes each bundle file's pinned revision) — skips |
| security/test_round6_generators.py::test_g8_huge_input_pictures_are_refused | security.test_round6_generators :: test_g8_huge_input_pictures_are_refused (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/security_test.cpp g8_input_pictures_are_capped_from_the_header — skips |
| security/test_round6_generators.py::test_g7_voice_enrolment_is_rate_limited_and_capped_before_decoding | security.test_round6_generators :: test_g7_voice_enrolment_is_rate_limited_and_capped_before_decoding (skips) | dropped: in-process test of the Python app — cpp/tests/feat_audio3d/routes_test.cpp voice_enrolment_order_round6_g7 — skips |
| security/test_round6_generators.py::test_g9_voice_and_language_names_are_validated | security.test_round6_generators :: test_g9_voice_and_language_names_are_validated (skips) | dropped: in-process test of the Python app — cpp/tests/feat_audio3d/unit_test.cpp audio_names_are_checked_round6_g9 — skips |
| security/test_round6_generators.py::test_g4_a_job_past_its_time_limit_is_stopped | security.test_round6_generators :: test_g4_a_job_past_its_time_limit_is_stopped (skips) | dropped: in-process test of the Python app — cpp/tests/feat_audio3d/helper_test.cpp legacy_worker_runs_and_time_limit_kills_round6_g4; cpp/tests/feat_imagegen/security_test.cpp g4_cancel_and_time_limit_stop_the_process_group — skips |
| security/test_round6_generators.py::test_g4_job_limits_have_generous_defaults | security.test_round6_generators :: test_g4_job_limits_have_generous_defaults (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/fixtures_test.cpp fixture_engine_failure_and_timeout_texts_match_python (limits 1800/7200); cpp/tests/feat_audio3d/settings_test.cpp (job_limit); video >= 5940 s requested from feat_imagegen — skips |
| security/test_round6_generators.py::test_g4_admin_lists_and_cancels_any_accounts_job | security.test_round6_generators :: test_g4_admin_lists_and_cancels_any_accounts_job (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/security_test.cpp g4_admin_lists_and_cancels_every_account_job — skips |
| security/test_round6_generators.py::test_g11_engine_error_line_is_not_shown_to_the_account | security.test_round6_generators :: test_g11_engine_error_line_is_not_shown_to_the_account (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/security_test.cpp g11_engine_lines_reach_admins_only; cpp/tests/feat_imagegen/fixtures_test.cpp fixture_engine_failure_and_timeout_texts_match_python — skips |
| security/test_round6_generators.py::test_g11_audio_worker_message_is_admin_only | security.test_round6_generators :: test_g11_audio_worker_message_is_admin_only (skips) | dropped: in-process test of the Python app — cpp/tests/feat_audio3d/routes_test.cpp engine_errors_are_admin_only_round6_g11 — skips |
| security/test_round6_generators.py::test_g10_python_worker_exits_when_its_server_is_killed | security.test_round6_generators :: test_g10_python_worker_exits_when_its_server_is_killed (skips) | dropped: in-process test of the Python app — cpp/tests/proc/guardian_test.cpp guardian_kills_the_grandchild_when_the_parent_is_sigkilled, parent_watch_fires_when_the_process_exits — skips |
| security/test_round6_generators.py::test_g10_next_start_stops_strays_it_recorded_and_nothing_else | security.test_round6_generators :: test_g10_next_start_stops_strays_it_recorded_and_nothing_else (skips) | dropped: in-process test of the Python app — partly cpp/tests/feat_localmodels/llama_test.cpp llama_stray_sweep (llama.cpp only); generation-engine strays (recorded pid files, reused pid left alone) requested from media / feat_imagegen — skips |
| security/test_round6_generators.py::test_g10_engines_record_their_children | security.test_round6_generators :: test_g10_engines_record_their_children (skips) | dropped: in-process test of the Python app — a source inspection of the Python engines; in C++ every engine child runs under proc's guardian: cpp/tests/feat_imagegen/security_test.cpp g4_cancel_and_time_limit_stop_the_process_group, cpp/tests/feat_audio3d/legacy3d_test.cpp legacy_threed_worker_sandboxed_ — skips |
| security/test_round6_generators.py::test_x2_image_jobs_wait_in_the_shared_fifo_and_can_be_cancelled_while_waiting | security.test_round6_generators :: test_x2_image_jobs_wait_in_the_shared_fifo_and_can_be_cancelled_while_waiting (skips) | dropped: in-process test of the Python app — cpp/tests/feat_audio3d/routes_test.cpp one_heavy_job_at_a_time_fifo_and_cancel (FIFO across image and audio kinds requested from feat_imagegen) — skips |
| security/test_round6_generators.py::test_x7_speech_to_text_is_charged_by_audio_seconds | security.test_round6_generators :: test_x7_speech_to_text_is_charged_by_audio_seconds (skips) | dropped: in-process test of the Python app — cpp/tests/feat_apicompat/routes_test.cpp transcription_is_capped_charged_and_formatted — skips |
| security/test_round6_generators.py::test_speech_v1_is_charged_once_to_the_key_and_not_kept | security.test_round6_generators :: test_speech_v1_is_charged_once_to_the_key_and_not_kept (skips) | dropped: in-process test of the Python app — cpp/tests/feat_audio3d/routes_test.cpp speak_result_is_not_kept — skips |
| security/test_round6_generators.py::test_x4_image_jobs_are_charged_to_the_callers_principal | security.test_round6_generators :: test_x4_image_jobs_are_charged_to_the_callers_principal (skips) | dropped: in-process test of the Python app — cpp/tests/feat_imagegen/security_test.cpp x8_storage_cap_and_x4_usage_charged_to_the_caller — skips |
| security/test_round6_generators.py::test_x8_storage_cap_refuses_new_jobs | security.test_round6_generators :: test_x8_storage_cap_refuses_new_jobs (skips) | dropped: in-process test of the Python app — cpp/tests/feat_audio3d/routes_test.cpp storage_cap_round6_x8_and_quota; cpp/tests/feat_imagegen/security_test.cpp x8_storage_cap_and_x4_usage_charged_to_the_caller — skips |
| security/test_round6_generators.py::test_s2_speech_model_load_makes_no_hub_request | security.test_round6_generators :: test_s2_speech_model_load_makes_no_hub_request (skips) | dropped: in-process test of the Python app — models load only in sandboxed helpers without network: cpp/tests/feat_helpers/host_test.cpp host_sandbox_refuses_writes_outside_and_network (an engine-side test that a config naming a hub tokenizer opens no connection is requested from the speech engine packag — skips |
| security/test_round6_supply.py::test_s1_hostile_processor_template_runs_nothing | security.test_round6_supply :: test_s1_hostile_processor_template_runs_nothing (skips) | dropped: in-process test of the Python app — none yet: the C++ Jinja interpreter (NP-05) has no Python object model, but a test that \{{ cycler.__init__.__globals__.os.system(...) }}\ in processor_config.json renders to an error and runs nothing is requested from jinja / engine (vision processor path) — skips |
| security/test_round6_supply.py::test_s1_processor_apply_chat_template_never_called | security.test_round6_supply :: test_s1_processor_apply_chat_template_never_called (skips) | dropped: in-process test of the Python app — there is no processor or transformers renderer; every chat template goes through the one C++ Jinja interpreter (cpp/tests/jinja) — skips |
| security/test_round6_supply.py::test_s1_unsandboxed_renderers_in_libraries_are_known | security.test_round6_supply :: test_s1_unsandboxed_renderers_in_libraries_are_known (skips) | dropped: in-process test of the Python app — scans mlx_vlm / mlx_lm / mlx_audio Python sources, which the C++ product does not contain — skips |
| security/test_round6_supply.py::test_s5_clean_folder_still_passes | security.test_round6_supply :: test_s5_clean_folder_still_passes (skips) | dropped: in-process test of the Python app — cpp/tests/feat_localmodels/units_test.cpp safety_s5_clean_folder_still_passes) PARAM_TEST(test_s5_scan_fails_closed, std::string, {{big-config, big-config}, {bad-config, bad-config}, {bom-model-file, bom-model-file}, {dirlink, dirlink}, {hidden, hidden}, {pick — skips |
| security/test_round6_supply.py::test_s5_scan_fails_closed | security.test_round6_supply :: test_s5_scan_fails_closed | ported — skips |
| security/test_round6_supply.py::test_s5_single_file_content | security.test_round6_supply :: test_s5_single_file_content (skips) | dropped: in-process test of the Python app — cpp/tests/feat_localmodels/units_test.cpp safety_single_files — skips |
| security/test_round6_supply.py::test_s6_guard_covers_every_unpickler | security.test_round6_supply :: test_s6_guard_covers_every_unpickler (skips) | dropped: in-process test of the Python app — the C++ product has no unpickler at all (safetensors and GGUF only); pickle content is refused by the folder scan: cpp/tests/feat_localmodels/units_test.cpp safety_strict_refuses_pickle_code_and_remote_code — skips |
| security/test_round6_supply.py::test_s4_llama_pin_digest_is_in_the_source_not_from_the_network | security.test_round6_supply :: test_s4_llama_pin_digest_is_in_the_source_not_from_the_network (skips) | dropped: in-process test of the Python app — cpp/tests/feat_appmgmt/engines_test.cpp engines_setup_llama_test_pin, engines_maintainer_install_cases — skips |
| security/test_round6_supply.py::test_s7_older_signed_feed_is_refused | security.test_round6_supply :: test_s7_older_signed_feed_is_refused (skips) | dropped: in-process test of the Python app — cpp/tests/feat_helpers/appupdate_test.cpp appupdate_check_fresh_rules, appupdate_updater_flow — skips |
| security/test_round6_supply.py::test_s7_expired_future_and_missing_issue_time | security.test_round6_supply :: test_s7_expired_future_and_missing_issue_time (skips) | dropped: in-process test of the Python app — cpp/tests/feat_helpers/appupdate_test.cpp appupdate_check_fresh_rules, appupdate_feed_parsing_matches_python — skips |
| security/test_round6_supply.py::test_s7_tool_sets_issue_time_and_expiry | security.test_round6_supply :: test_s7_tool_sets_issue_time_and_expiry (skips) | dropped: in-process test of the Python app — partly cpp/tests/buildtools/ed25519_sign_test.cpp ed25519_sign_is_accepted_by_the_app_verifier_and_tampering_is_refused; a test that astrala-sign-update-feed sets issued / expires (30 days) is requested from buildtools (NP-07) — skips |
| security/test_round6_supply.py::test_s8_requirements_pin_mlx_audio_and_direct_imports | security.test_round6_supply :: test_s8_requirements_pin_mlx_audio_and_direct_imports (skips) | dropped: in-process test of the Python app — requirements*.txt pin Python packages; MLX is removed and the C++ build links only system libraries (NOPY.md) — skips |
| security/test_round6_supply.py::test_s9_converter_is_isolated_and_fetches_no_code | security.test_round6_supply :: test_s9_converter_is_isolated_and_fetches_no_code (skips) | dropped: in-process test of the Python app — MLX conversion is removed (NOPY.md); there is no converter left to isolate — skips |
| security/test_round6_supply.py::test_hub_speech_plan_keeps_the_download_filter | security.test_round6_supply :: test_hub_speech_plan_keeps_the_download_filter | ported — skips |
| security/test_route_policy.py::test_every_route_is_classified | security.test_route_policy :: test_every_route_is_classified | ported — passes |
| security/test_route_policy.py::test_public_routes_are_the_documented_ones | security.test_route_policy :: test_public_routes_are_the_documented_ones | ported — passes |
| security/test_route_policy.py::test_host_and_deployment_routes_are_admin_only | security.test_route_policy :: test_host_and_deployment_routes_are_admin_only | ported — passes |
| security/test_route_policy.py::test_unknown_route_fails_closed | security.test_route_policy :: test_unknown_route_fails_closed | ported — skips |
| security/test_route_policy.py::test_security_doc_table_is_current | security.test_route_policy :: test_security_doc_table_is_current | ported — passes |
| security/test_selftools_policy.py::test_policy_matrix | security.test_selftools_policy :: test_policy_matrix | ported — skips |
| security/test_selftools_policy.py::test_always_ask_asks_in_auto_and_is_refused_without_an_approver | security.test_selftools_policy :: test_always_ask_asks_in_auto_and_is_refused_without_an_approver | ported — skips |
| security/test_selftools_policy.py::test_builder_cannot_escalate_an_agent | security.test_selftools_policy :: test_builder_cannot_escalate_an_agent | ported — passes |
| security/test_selftools_policy.py::test_accounts_are_isolated | security.test_selftools_policy :: test_accounts_are_isolated | ported — passes |
| security/test_selftools_policy.py::test_secrets_never_appear_in_any_result | security.test_selftools_policy :: test_secrets_never_appear_in_any_result | ported — passes |
| security/test_selftools_policy.py::test_role_matrix_and_user_prefs_cap | security.test_selftools_policy :: test_role_matrix_and_user_prefs_cap | ported — passes |
| security/test_selftools_policy.py::test_create_area_matrix_is_exhaustive | security.test_selftools_policy :: test_create_area_matrix_is_exhaustive | re-specified 2026-12-10 — passes |
| security/test_server_mode.py::test_api_key_cannot_drive_the_app_api | security.test_server_mode :: test_api_key_cannot_drive_the_app_api | ported — passes |
| security/test_server_mode.py::test_static_shell_redirects_and_every_html_has_a_policy | security.test_server_mode :: test_static_shell_redirects_and_every_html_has_a_policy | ported — passes |
| security/test_server_mode.py::test_anonymous_large_body_is_refused_before_parsing | security.test_server_mode :: test_anonymous_large_body_is_refused_before_parsing | ported — passes |
| security/test_server_mode.py::test_builder_import_cannot_smuggle_sources_or_cwd | security.test_server_mode :: test_builder_import_cannot_smuggle_sources_or_cwd | ported — passes |
| security/test_server_mode.py::test_published_agent_stops_when_owner_is_disabled | security.test_server_mode :: test_published_agent_stops_when_owner_is_disabled | ported — passes |
| security/test_server_mode.py::test_security_selfcheck_route | security.test_server_mode :: test_security_selfcheck_route | ported — passes |
| security/test_server_mode.py::test_model_restricted_key_on_every_model_endpoint | security.test_server_mode :: test_model_restricted_key_on_every_model_endpoint | ported — passes |
| security/test_server_mode.py::test_published_agent_is_unpublished_with_its_owner | security.test_server_mode :: test_published_agent_is_unpublished_with_its_owner | ported — passes |
| security/test_server_mode.py::test_large_body_cap_needs_a_real_credential | security.test_server_mode :: test_large_body_cap_needs_a_real_credential | ported — passes |
| security/test_server_mode.py::test_shared_agent_limits_cannot_be_lifted_per_request | security.test_server_mode :: test_shared_agent_limits_cannot_be_lifted_per_request | ported — passes |
| security/test_server_mode.py::test_server_locations_are_for_administrators | security.test_server_mode :: test_server_locations_are_for_administrators | ported — passes |
| security/test_server_mode.py::test_create_admin_command | security.test_server_mode :: test_create_admin_command | ported — passes |
| integration/test_actions_server.py::test_secret_never_returned | integration.test_actions_server :: test_secret_never_returned | ported — passes |
| integration/test_actions_server.py::test_agent_calls_get_action_without_approval | integration.test_actions_server :: test_agent_calls_get_action_without_approval | ported — passes |
| integration/test_actions_server.py::test_non_get_action_asks_and_deny_blocks | integration.test_actions_server :: test_non_get_action_asks_and_deny_blocks | ported — passes |
| integration/test_actions_server.py::test_handoff_nested | integration.test_actions_server :: test_handoff_nested | ported — passes |
| integration/test_actions_server.py::test_webhook_trigger_end_to_end | integration.test_actions_server :: test_webhook_trigger_end_to_end | ported — passes |
| integration/test_actions_server.py::test_schedule_validation_and_folder_trigger_local | integration.test_actions_server :: test_schedule_validation_and_folder_trigger_local | ported — passes |
| integration/test_actions_server.py::test_server_mode_isolation_and_roles | integration.test_actions_server :: test_server_mode_isolation_and_roles | ported — passes |
| integration/test_api.py::test_health_ready_status | integration.test_api :: test_health_ready_status | ported — passes |
| integration/test_api.py::test_models_have_capabilities | integration.test_api :: test_models_have_capabilities | ported — passes |
| integration/test_api.py::test_chat_streams_text_thinking_and_stats | integration.test_api :: test_chat_streams_text_thinking_and_stats | ported — passes |
| integration/test_api.py::test_tag_parsed_tool_calls | integration.test_api :: test_tag_parsed_tool_calls | ported — passes |
| integration/test_api.py::test_ask_mode_allow_deny_always | integration.test_api :: test_ask_mode_allow_deny_always | re-specified 2026-12-10 — passes |
| integration/test_api.py::test_auto_mode_asks_nothing | integration.test_api :: test_auto_mode_asks_nothing | re-specified 2026-12-10 — passes |
| integration/test_api.py::test_plan_mode_offers_only_read_only_tools | integration.test_api :: test_plan_mode_offers_only_read_only_tools | ported — passes |
| integration/test_api.py::test_topics_trigger_and_script | integration.test_api :: test_topics_trigger_and_script | ported — passes |
| integration/test_api.py::test_knowledge_base_end_to_end | integration.test_api :: test_knowledge_base_end_to_end | ported — passes |
| integration/test_api.py::test_agents_crud_duplicate_export_import | integration.test_api :: test_agents_crud_duplicate_export_import | re-specified 2026-12-10 — passes |
| integration/test_api.py::test_per_chat_model_and_context | integration.test_api :: test_per_chat_model_and_context | ported — passes |
| integration/test_api.py::test_sessions_list_search_export | integration.test_api :: test_sessions_list_search_export | ported — passes |
| integration/test_api.py::test_analytics_and_exports | integration.test_api :: test_analytics_and_exports | ported — passes |
| integration/test_api.py::test_clear_data | integration.test_api :: test_clear_data | ported — passes |
| integration/test_api.py::test_settings_roundtrip | integration.test_api :: test_settings_roundtrip | ported — passes |
| integration/test_api.py::test_presets_roundtrip | integration.test_api :: test_presets_roundtrip | ported — passes |
| integration/test_api.py::test_compact | integration.test_api :: test_compact | ported — passes |
| integration/test_api.py::test_stop | integration.test_api :: test_stop | ported — passes |
| integration/test_api.py::test_v1_models_and_completions | integration.test_api :: test_v1_models_and_completions | ported — passes |
| integration/test_api.py::test_cross_origin_and_host | integration.test_api :: test_cross_origin_and_host | ported — passes |
| integration/test_api.py::test_shell_headers_and_gzip | integration.test_api :: test_shell_headers_and_gzip | ported — passes |
| integration/test_api.py::test_legacy_token_mode | integration.test_api :: test_legacy_token_mode | ported — passes |
| integration/test_apicompat.py::test_anthropic_sdk_plain_stream_tools_thinking | integration.test_apicompat :: test_anthropic_sdk_plain_stream_tools_thinking | ported — passes |
| integration/test_apicompat.py::test_anthropic_stop_sequence_and_errors | integration.test_apicompat :: test_anthropic_stop_sequence_and_errors | ported — passes |
| integration/test_apicompat.py::test_auth_header_variants_never_fall_back | integration.test_apicompat :: test_auth_header_variants_never_fall_back | ported — passes |
| integration/test_apicompat.py::test_ollama_surface | integration.test_apicompat :: test_ollama_surface | ported — passes |
| integration/test_apicompat.py::test_responses_api | integration.test_apicompat :: test_responses_api | ported — passes |
| integration/test_apicompat.py::test_limits_rpm_tokens_expiry_revocation | integration.test_apicompat :: test_limits_rpm_tokens_expiry_revocation | ported — passes |
| integration/test_apicompat.py::test_model_and_surface_restrictions | integration.test_apicompat :: test_model_and_surface_restrictions | ported — passes |
| integration/test_apicompat.py::test_log_rows_without_secrets_and_isolation | integration.test_apicompat :: test_log_rows_without_secrets_and_isolation | ported — passes |
| integration/test_apicompat.py::test_local_mode_keys_optional_and_token_still_required | integration.test_apicompat :: test_local_mode_keys_optional_and_token_still_required | ported — passes |
| integration/test_appupdate_server.py::test_automatic_check_runs_once | integration.test_appupdate_server :: test_automatic_check_runs_once | ported — passes |
| integration/test_appupdate_server.py::test_manual_check_skip_remind | integration.test_appupdate_server :: test_manual_check_skip_remind | ported — passes |
| integration/test_appupdate_server.py::test_critical_and_errors | integration.test_appupdate_server :: test_critical_and_errors | ported — passes |
| integration/test_appupdate_server.py::test_settings_only_auto | integration.test_appupdate_server :: test_settings_only_auto | ported — passes |
| integration/test_appupdate_server.py::test_daily_limit_survives_restart | integration.test_appupdate_server :: test_daily_limit_survives_restart | ported — passes |
| integration/test_appupdate_server.py::test_component_update_routes_off_by_default | integration.test_appupdate_server :: test_component_update_routes_off_by_default | ported — passes |
| integration/test_appupdate_server.py::test_not_configured_fetches_nothing | integration.test_appupdate_server :: test_not_configured_fetches_nothing | ported — passes |
| integration/test_appupdate_server.py::test_server_mode_roles | integration.test_appupdate_server :: test_server_mode_roles | ported — passes |
| integration/test_appx_server.py::test_service_worker_and_manifest_headers | integration.test_appx_server :: test_service_worker_and_manifest_headers | ported — passes |
| integration/test_appx_server.py::test_shell_keeps_strict_csp_and_loads_appx | integration.test_appx_server :: test_shell_keeps_strict_csp_and_loads_appx | ported — passes |
| integration/test_appx_server.py::test_lock_refuses_api_calls | integration.test_appx_server :: test_lock_refuses_api_calls | ported — passes |
| integration/test_appx_server.py::test_launch_at_login_writes_plist_in_scratch | integration.test_appx_server :: test_launch_at_login_writes_plist_in_scratch | ported — passes |
| integration/test_appx_server.py::test_server_mode_prefs_are_per_user | integration.test_appx_server :: test_server_mode_prefs_are_per_user | ported — passes |
| integration/test_appx_server.py::test_server_mode_roles | integration.test_appx_server :: test_server_mode_roles | ported — passes |
| integration/test_audiogen_real.py::test_builtin_voice_and_enrolment_then_clone | — | dropped: real MLX Audio TTS / voice cloning models (NOPY.md) |
| integration/test_audiogen_real.py::test_instrumental | — | dropped: real MLX Audio TTS / voice cloning models (NOPY.md) |
| integration/test_audiogen_real.py::test_song_with_lyrics | — | dropped: real MLX Audio TTS / voice cloning models (NOPY.md) |
| integration/test_audiogen_server.py::test_status_and_roles | — | dropped: the MLX audio engine (Pocket TTS speech, voice cloning / custom voices, MLX music) is removed (NOPY.md); music returns with acestep.cpp under a new API |
| integration/test_audiogen_server.py::test_speech_and_music_jobs_and_isolation | — | dropped: the MLX audio engine (Pocket TTS speech, voice cloning / custom voices, MLX music) is removed (NOPY.md); music returns with acestep.cpp under a new API |
| integration/test_audiogen_server.py::test_cancel | — | dropped: the MLX audio engine (Pocket TTS speech, voice cloning / custom voices, MLX music) is removed (NOPY.md); music returns with acestep.cpp under a new API |
| integration/test_audiogen_server.py::test_custom_voice_upload_consent_and_isolation | — | dropped: the MLX audio engine (Pocket TTS speech, voice cloning / custom voices, MLX music) is removed (NOPY.md); music returns with acestep.cpp under a new API |
| integration/test_audiogen_server.py::test_v1_audio_speech_uses_a_create_audio_model_with_builtin_voices_only | — | dropped: the MLX audio engine (Pocket TTS speech, voice cloning / custom voices, MLX music) is removed (NOPY.md); music returns with acestep.cpp under a new API |
| integration/test_audioin_real.py::test_spoken_question_heard_by_omni_and_transcribed_for_others | — | dropped: the input clip is spoken by MLX Pocket TTS and transcribed by MLX Whisper (NOPY.md); a whisper.cpp real-model test is for the speech engine builder |
| integration/test_audioin_server.py::test_loaded_status_and_roles | integration.test_audioin_server :: test_loaded_status_and_roles | ported — passes |
| integration/test_audioin_server.py::test_upload_sniffed_capped_transcribed_and_owned | integration.test_audioin_server :: test_upload_sniffed_capped_transcribed_and_owned | ported — passes |
| integration/test_audioin_server.py::test_chat_turn_gives_a_transcript_to_a_model_that_cannot_hear | integration.test_audioin_server :: test_chat_turn_gives_a_transcript_to_a_model_that_cannot_hear | ported — passes |
| integration/test_audioin_server.py::test_v1_input_audio_is_transcribed_for_a_model_that_cannot_hear | integration.test_audioin_server :: test_v1_input_audio_is_transcribed_for_a_model_that_cannot_hear | ported — passes |
| integration/test_chatcore.py::test_options_reach_ollama_natively | integration.test_chatcore :: test_options_reach_ollama_natively | ported — passes |
| integration/test_chatcore.py::test_options_reach_lmstudio_openai_shape | integration.test_chatcore :: test_options_reach_lmstudio_openai_shape | ported — passes |
| integration/test_chatcore.py::test_temporary_chat_is_not_stored | integration.test_chatcore :: test_temporary_chat_is_not_stored | ported — passes |
| integration/test_chatcore.py::test_cwd_refused_for_ordinary_user | integration.test_chatcore :: test_cwd_refused_for_ordinary_user | ported — passes |
| integration/test_chatcore.py::test_sidebar_routes_and_isolation | integration.test_chatcore :: test_sidebar_routes_and_isolation | ported — passes |
| integration/test_chatcore_real.py::test_real_model_structured_seed_prefill_continue | integration.test_chatcore_real :: test_real_model_structured_seed_prefill_continue | ported — skips |
| integration/test_chatx.py::test_anonymous_is_refused | integration.test_chatx :: test_anonymous_is_refused | ported — passes |
| integration/test_chatx.py::test_extract_text_docx_and_refusals | integration.test_chatx :: test_extract_text_docx_and_refusals | ported — passes |
| integration/test_chatx.py::test_share_is_owned_and_inert | integration.test_chatx :: test_share_is_owned_and_inert | ported — passes |
| integration/test_chatx.py::test_prompts_crud_isolation_and_sharing | integration.test_chatx :: test_prompts_crud_isolation_and_sharing | ported — passes |
| integration/test_chatx.py::test_canvas_frame_headers | integration.test_chatx :: test_canvas_frame_headers | ported — passes |
| integration/test_chatx.py::test_compare_runs_isolation_votes_and_validation | integration.test_chatx :: test_compare_runs_isolation_votes_and_validation | ported — passes |
| integration/test_cli_runner.py::test_prompt_streams_text_and_exit_zero | integration.test_cli_runner :: test_prompt_streams_text_and_exit_zero | ported — skips |
| integration/test_cli_runner.py::test_pipe_and_json_output | integration.test_cli_runner :: test_pipe_and_json_output | ported — skips |
| integration/test_cli_runner.py::test_stream_json_and_headless_approval_refused | integration.test_cli_runner :: test_stream_json_and_headless_approval_refused | ported — skips |
| integration/test_cli_runner.py::test_allow_lets_the_tool_run_without_asking | integration.test_cli_runner :: test_allow_lets_the_tool_run_without_asking | ported — skips |
| integration/test_cli_runner.py::test_models_chats_status_and_usage_errors | integration.test_cli_runner :: test_models_chats_status_and_usage_errors | ported — skips |
| integration/test_cli_runner.py::test_key_handling | integration.test_cli_runner :: test_key_handling | ported — skips |
| integration/test_cli_runner.py::test_server_mode_with_personal_key | integration.test_cli_runner :: test_server_mode_with_personal_key | ported — skips |
| integration/test_codeenv_server.py::test_non_admins_get_403_everywhere | integration.test_codeenv_server :: test_non_admins_get_403_everywhere | ported — passes |
| integration/test_codeenv_server.py::test_admin_browse_recent_mkdir_info | integration.test_codeenv_server :: test_admin_browse_recent_mkdir_info | ported — passes |
| integration/test_codeenv_server.py::test_protected_and_bad_paths_refused | integration.test_codeenv_server :: test_protected_and_bad_paths_refused | ported — passes |
| integration/test_codeenv_server.py::test_post_needs_csrf | integration.test_codeenv_server :: test_post_needs_csrf | ported — passes |
| integration/test_codeenv_server.py::test_task_with_folder_is_listed_under_it | integration.test_codeenv_server :: test_task_with_folder_is_listed_under_it | ported — passes |
| integration/test_dataops.py::test_backup_wipe_restore_local | integration.test_dataops :: test_backup_wipe_restore_local | ported — passes |
| integration/test_dataops.py::test_encrypted_backup_and_secret_confirmation_over_api | integration.test_dataops :: test_encrypted_backup_and_secret_confirmation_over_api | ported — passes |
| integration/test_dataops.py::test_scheduled_backup_rotation | integration.test_dataops :: test_scheduled_backup_rotation | ported — passes |
| integration/test_dataops.py::test_server_mode_roles_export_and_delete | integration.test_dataops :: test_server_mode_roles_export_and_delete | ported — passes |
| integration/test_dataops.py::test_server_mode_restore_ends_every_session | integration.test_dataops :: test_server_mode_restore_ends_every_session | ported — passes |
| integration/test_devtools_server.py::test_non_admins_get_403_everywhere | integration.test_devtools_server :: test_non_admins_get_403_everywhere | ported — passes |
| integration/test_devtools_server.py::test_admin_flow_and_root_ownership | integration.test_devtools_server :: test_admin_flow_and_root_ownership | ported — passes |
| integration/test_engines_server.py::test_list | integration.test_engines_server :: test_list | re-specified 2026-12-10 (engines ship with the app) — passes |
| integration/test_engines_server.py::test_check_and_install_upgrade_downgrade | integration.test_engines_server :: test_check_and_install_upgrade_downgrade | re-specified 2026-12-10 (engines ship with the app) — passes |
| integration/test_engines_server.py::test_broken_version_rolls_back | integration.test_engines_server :: test_broken_version_rolls_back | re-specified 2026-12-10 (engines ship with the app) — passes |
| integration/test_engines_server.py::test_llama_runtime | integration.test_engines_server :: test_llama_runtime | re-specified 2026-12-10 (engines ship with the app) — passes |
| integration/test_engines_server.py::test_audit_rows | integration.test_engines_server :: test_audit_rows | re-specified 2026-12-10 (engines ship with the app) — passes |
| integration/test_engines_server.py::test_restart | integration.test_engines_server :: test_restart | re-specified 2026-12-10 (engines ship with the app) — passes |
| integration/test_engines_server.py::test_server_mode_roles_and_switch | integration.test_engines_server :: test_server_mode_roles_and_switch | re-specified 2026-12-10 — passes |
| integration/test_engines_server.py::test_server_mode_updates_allowed | integration.test_engines_server :: test_server_mode_updates_allowed | re-specified 2026-12-10 — passes |
| integration/test_engines_server.py::test_pinned_llama_setup | integration.test_engines_server :: test_pinned_llama_setup | re-specified 2026-12-10 (engines ship with the app) — passes |
| integration/test_flows_server.py::test_flows_route_stores_flows_in_the_agent | integration.test_flows_server :: test_flows_route_stores_flows_in_the_agent | ported — passes |
| integration/test_flows_server.py::test_multi_turn_flow_through_api_chat | integration.test_flows_server :: test_multi_turn_flow_through_api_chat | ported — passes |
| integration/test_flows_server.py::test_published_agent_runs_the_flow_from_its_snapshot | integration.test_flows_server :: test_published_agent_runs_the_flow_from_its_snapshot | ported — passes |
| integration/test_flows_server.py::test_export_and_import_carry_flows | integration.test_flows_server :: test_export_and_import_carry_flows | ported — passes |
| integration/test_flows_server.py::test_ownership_and_roles_in_server_mode | integration.test_flows_server :: test_ownership_and_roles_in_server_mode | ported — passes |
| integration/test_imagegen_real.py::test_qwen_image_turbo_generates_and_unloads | integration.test_imagegen_real :: test_qwen_image_turbo_generates_and_unloads | ported — skips |
| integration/test_imagegen_real.py::test_rerank_orders_by_relevance_and_stops_when_idle | integration.test_imagegen_real :: test_rerank_orders_by_relevance_and_stops_when_idle | ported — skips |
| integration/test_imagegen_real.py::test_family_generates_a_real_image | integration.test_imagegen_real :: test_family_generates_a_real_image | ported — skips |
| integration/test_imagegen_server.py::test_status_lists_local_model | integration.test_imagegen_server :: test_status_lists_local_model | ported — passes |
| integration/test_imagegen_server.py::test_job_gallery_and_isolation | integration.test_imagegen_server :: test_job_gallery_and_isolation | ported — passes |
| integration/test_imagegen_server.py::test_cancel_and_bad_input | integration.test_imagegen_server :: test_cancel_and_bad_input | ported — passes |
| integration/test_imagegen_server.py::test_v1_generation_and_edit_use_local_engine | integration.test_imagegen_server :: test_v1_generation_and_edit_use_local_engine | ported — passes |
| integration/test_imagegen_server.py::test_setup_is_admin_only | integration.test_imagegen_server :: test_setup_is_admin_only | ported — passes |
| integration/test_imagegen_server.py::test_model_picker_lists_every_family | integration.test_imagegen_server :: test_model_picker_lists_every_family | ported — passes |
| integration/test_imagegen_server.py::test_each_family_runs_with_its_recipe | integration.test_imagegen_server :: test_each_family_runs_with_its_recipe | ported — passes |
| integration/test_imagegen_server.py::test_setup_per_family | integration.test_imagegen_server :: test_setup_per_family | ported — passes |
| integration/test_insights_server.py::test_users_see_only_their_own_numbers | integration.test_insights_server :: test_users_see_only_their_own_numbers | ported — passes |
| integration/test_insights_server.py::test_host_views_are_admin_only | integration.test_insights_server :: test_host_views_are_admin_only | ported — passes |
| integration/test_insights_server.py::test_anonymous_refused_everywhere | integration.test_insights_server :: test_anonymous_refused_everywhere | ported — passes |
| integration/test_insights_server.py::test_admin_usage_and_csv | integration.test_insights_server :: test_admin_usage_and_csv | ported — passes |
| integration/test_insights_server.py::test_token_csv_export_is_scoped | integration.test_insights_server :: test_token_csv_export_is_scoped | ported — passes |
| integration/test_insights_server.py::test_prefs_are_per_account_and_validated | integration.test_insights_server :: test_prefs_are_per_account_and_validated | ported — passes |
| integration/test_insights_server.py::test_alerts_fire_and_belong_to_their_owner | integration.test_insights_server :: test_alerts_fire_and_belong_to_their_owner | ported — passes |
| integration/test_insights_server.py::test_reports_generate_download_delete | integration.test_insights_server :: test_reports_generate_download_delete | ported — passes |
| integration/test_insights_server.py::test_local_mode_live_and_memory_samples | integration.test_insights_server :: test_local_mode_live_and_memory_samples | ported — passes |
| integration/test_isolation.py::test_anonymous_is_refused | integration.test_isolation :: test_anonymous_is_refused | ported — passes |
| integration/test_isolation.py::test_anonymous_page_redirects_to_login | integration.test_isolation :: test_anonymous_page_redirects_to_login | ported — passes |
| integration/test_isolation.py::test_foreign_chat_is_invisible | integration.test_isolation :: test_foreign_chat_is_invisible | ported — passes |
| integration/test_isolation.py::test_foreign_chat_cannot_be_changed_or_deleted | integration.test_isolation :: test_foreign_chat_cannot_be_changed_or_deleted | ported — passes |
| integration/test_isolation.py::test_foreign_chat_cannot_be_continued_or_compacted | integration.test_isolation :: test_foreign_chat_cannot_be_continued_or_compacted | ported — passes |
| integration/test_isolation.py::test_model_info_does_not_leak_foreign_chat_context | integration.test_isolation :: test_model_info_does_not_leak_foreign_chat_context | ported — passes |
| integration/test_isolation.py::test_private_agent_is_invisible_and_unusable | integration.test_isolation :: test_private_agent_is_invisible_and_unusable | ported — passes |
| integration/test_isolation.py::test_private_agent_cannot_be_edited_by_another_builder | integration.test_isolation :: test_private_agent_cannot_be_edited_by_another_builder | ported — passes |
| integration/test_isolation.py::test_users_cannot_touch_agent_management | integration.test_isolation :: test_users_cannot_touch_agent_management | ported — passes |
| integration/test_isolation.py::test_shared_agent_shows_only_public_fields | integration.test_isolation :: test_shared_agent_shows_only_public_fields | ported — passes |
| integration/test_isolation.py::test_shared_agent_can_be_used_not_edited | integration.test_isolation :: test_shared_agent_can_be_used_not_edited | ported — passes |
| integration/test_isolation.py::test_shared_agent_keeps_its_instructions_when_a_user_sends_a_system_prompt | integration.test_isolation :: test_shared_agent_keeps_its_instructions_when_a_user_sends_a_system_prompt | ported — passes |
| integration/test_isolation.py::test_import_cannot_overwrite_someone_elses_agent | integration.test_isolation :: test_import_cannot_overwrite_someone_elses_agent | ported — passes |
| integration/test_isolation.py::test_users_cannot_use_kb_routes | integration.test_isolation :: test_users_cannot_use_kb_routes | ported — passes |
| integration/test_isolation.py::test_other_builder_cannot_read_or_write_kb | integration.test_isolation :: test_other_builder_cannot_read_or_write_kb | ported — passes |
| integration/test_isolation.py::test_kb_cannot_be_claimed_by_naming_its_id_in_another_agent | integration.test_isolation :: test_kb_cannot_be_claimed_by_naming_its_id_in_another_agent | ported — passes |
| integration/test_isolation.py::test_foreign_request_cannot_be_stopped | integration.test_isolation :: test_foreign_request_cannot_be_stopped | ported — passes |
| integration/test_isolation.py::test_foreign_approval_cannot_be_answered | integration.test_isolation :: test_foreign_approval_cannot_be_answered | ported — passes |
| integration/test_isolation.py::test_analytics_and_exports_are_per_account | integration.test_isolation :: test_analytics_and_exports_are_per_account | ported — passes |
| integration/test_isolation.py::test_clearing_all_only_touches_own_data | integration.test_isolation :: test_clearing_all_only_touches_own_data | ported — passes |
| integration/test_isolation.py::test_global_settings_are_admin_only | integration.test_isolation :: test_global_settings_are_admin_only | ported — passes |
| integration/test_isolation.py::test_personal_settings_are_per_user | integration.test_isolation :: test_personal_settings_are_per_user | ported — passes |
| integration/test_isolation.py::test_api_keys_are_per_user | integration.test_isolation :: test_api_keys_are_per_user | ported — passes |
| integration/test_isolation.py::test_v1_needs_credentials_and_attributes_usage | integration.test_isolation :: test_v1_needs_credentials_and_attributes_usage | ported — passes |
| integration/test_isolation.py::test_every_admin_route_refuses_users_and_builders | integration.test_isolation :: test_every_admin_route_refuses_users_and_builders | ported — passes |
| integration/test_isolation.py::test_unclassified_route_fails_closed | integration.test_isolation :: test_unclassified_route_fails_closed | ported — passes |
| integration/test_isolation.py::test_csrf_and_origin | integration.test_isolation :: test_csrf_and_origin | ported — passes |
| integration/test_isolation.py::test_unexpected_host_is_refused | integration.test_isolation :: test_unexpected_host_is_refused | ported — passes |
| integration/test_isolation.py::test_chat_body_cannot_escalate | integration.test_isolation :: test_chat_body_cannot_escalate | ported — passes |
| integration/test_isolation.py::test_builder_cannot_author_or_run_tool_code | integration.test_isolation :: test_builder_cannot_author_or_run_tool_code | re-specified 2026-12-10 — passes |
| integration/test_isolation.py::test_non_admin_model_load_is_polite | integration.test_isolation :: test_non_admin_model_load_is_polite | ported — passes |
| integration/test_isolation.py::test_web_fetch_refuses_internal_addresses_for_non_admins | integration.test_isolation :: test_web_fetch_refuses_internal_addresses_for_non_admins | ported — skips |
| integration/test_isolation.py::test_web_fetch_refuses_a_public_url_that_redirects_to_loopback | integration.test_isolation :: test_web_fetch_refuses_a_public_url_that_redirects_to_loopback | ported — skips |
| integration/test_isolation.py::test_import_cannot_smuggle_server_files_urls_or_cwd | integration.test_isolation :: test_import_cannot_smuggle_server_files_urls_or_cwd | ported — passes |
| integration/test_knowledgex_server.py::test_local_end_to_end | integration.test_knowledgex_server :: test_local_end_to_end | ported — passes |
| integration/test_knowledgex_server.py::test_local_chat_with_this_file | integration.test_knowledgex_server :: test_local_chat_with_this_file | ported — passes |
| integration/test_knowledgex_server.py::test_server_mode_ownership_and_guards | integration.test_knowledgex_server :: test_server_mode_ownership_and_guards | ported — passes |
| integration/test_knowledgex_server.py::test_server_mode_chat_files_are_private | integration.test_knowledgex_server :: test_server_mode_chat_files_are_private | ported — passes |
| integration/test_lanserve.py::test_loopback_owner_works_without_a_key_on_the_main_listener | integration.test_lanserve :: test_loopback_owner_works_without_a_key_on_the_main_listener | ported — passes |
| integration/test_lanserve.py::test_settings_status_before_enabling | integration.test_lanserve :: test_settings_status_before_enabling | ported — passes |
| integration/test_lanserve.py::test_validation | integration.test_lanserve :: test_validation | ported — passes |
| integration/test_lanserve.py::test_busy_port_gives_a_clear_error | integration.test_lanserve :: test_busy_port_gives_a_clear_error | ported — passes |
| integration/test_lanserve.py::test_loopback_listener_serves_only_the_published_surface | integration.test_lanserve :: test_loopback_listener_serves_only_the_published_surface | ported — passes |
| integration/test_lanserve.py::test_real_lan_address | integration.test_lanserve :: test_real_lan_address | ported — passes |
| integration/test_lanserve.py::test_enabled_setting_survives_a_restart_and_env_starts_it_headless | integration.test_lanserve :: test_enabled_setting_survives_a_restart_and_env_starts_it_headless | ported — passes |
| integration/test_license_server.py::test_trial_running_install_and_remove | integration.test_license_server :: test_trial_running_install_and_remove | ported — passes |
| integration/test_license_server.py::test_trial_expired_blocks_then_licence_unblocks | integration.test_license_server :: test_trial_expired_blocks_then_licence_unblocks | ported — passes |
| integration/test_license_server.py::test_source_build_is_unaffected | integration.test_license_server :: test_source_build_is_unaffected | ported — passes |
| integration/test_license_server.py::test_server_mode_roles_and_seats | integration.test_license_server :: test_server_mode_roles_and_seats | ported — passes |
| integration/test_macapp_bundle.py::test_bundle_signature_and_contents | — | dropped: drives the py2app Astrala.app (bundled Python, tools/build_macapp.py); the C++ app bundle needs its own test |
| integration/test_macapp_bundle.py::test_bundled_python_imports_heavy_packages | — | dropped: drives the py2app Astrala.app (bundled Python, tools/build_macapp.py); the C++ app bundle needs its own test |
| integration/test_macapp_bundle.py::test_run_stop_start_second_instance_quit | — | dropped: drives the py2app Astrala.app (bundled Python, tools/build_macapp.py); the C++ app bundle needs its own test |
| integration/test_macapp_bundle.py::test_taken_port_is_reported_not_killed | — | dropped: drives the py2app Astrala.app (bundled Python, tools/build_macapp.py); the C++ app bundle needs its own test |
| integration/test_macapp_bundle.py::test_unexpected_exit_restarts_with_backoff_then_gives_up | — | dropped: drives the py2app Astrala.app (bundled Python, tools/build_macapp.py); the C++ app bundle needs its own test |
| integration/test_mcpx_server.py::test_stdio_server_lifecycle_and_agent_call | integration.test_mcpx_server :: test_stdio_server_lifecycle_and_agent_call | ported — passes |
| integration/test_mcpx_server.py::test_interpreter_and_browser_tools_are_wired | integration.test_mcpx_server :: test_interpreter_and_browser_tools_are_wired | ported — passes |
| integration/test_mcpx_server.py::test_astrala_mcp_endpoint_with_sdk_client | integration.test_mcpx_server :: test_astrala_mcp_endpoint_with_sdk_client | ported — passes |
| integration/test_mcpx_server.py::test_server_mode_isolation_and_roles | integration.test_mcpx_server :: test_server_mode_isolation_and_roles | ported — passes |
| integration/test_mcpx_server.py::test_stdio_child_stops_with_the_app | integration.test_mcpx_server :: test_stdio_child_stops_with_the_app | ported — passes |
| integration/test_media.py::test_feature_loaded_and_status | integration.test_media :: test_feature_loaded_and_status | ported — passes |
| integration/test_media.py::test_media_settings_are_admin_only | integration.test_media :: test_media_settings_are_admin_only | ported — passes |
| integration/test_media.py::test_images_files_are_per_account | integration.test_media :: test_images_files_are_per_account | ported — passes |
| integration/test_media.py::test_speech_transcription_embeddings_remote | integration.test_media :: test_speech_transcription_embeddings_remote | ported — passes |
| integration/test_media.py::test_api_key_can_use_media_endpoints | integration.test_media :: test_api_key_can_use_media_endpoints | ported — passes |
| integration/test_media_cleanup.py::test_delete_user_data_removes_the_media_folder | integration.test_media_cleanup :: test_delete_user_data_removes_the_media_folder | ported — passes |
| integration/test_media_cleanup.py::test_sweep_with_zero_used_margin_keeps_a_draft_clip | integration.test_media_cleanup :: test_sweep_with_zero_used_margin_keeps_a_draft_clip | ported — passes |
| integration/test_media_real.py::test_tts_then_stt_round_trip | — | dropped: real MLX Pocket TTS + MLX Whisper models (NOPY.md) |
| integration/test_memory_real.py::test_llamacpp_is_unloaded_right_after_the_reply_and_memory_is_freed | integration.test_memory_real :: test_llamacpp_is_unloaded_right_after_the_reply_and_memory_is_freed | ported — skips |
| integration/test_memory_real.py::test_never_policy_keeps_it_and_explicit_unload_frees_it | integration.test_memory_real :: test_never_policy_keeps_it_and_explicit_unload_frees_it | ported — skips |
| integration/test_memory_real.py::test_cancelled_generation_still_unloads | integration.test_memory_real :: test_cancelled_generation_still_unloads | ported — skips |
| integration/test_memory_real.py::test_a_crashed_server_does_not_leave_its_model_behind | integration.test_memory_real :: test_a_crashed_server_does_not_leave_its_model_behind | ported — skips |
| integration/test_memory_real.py::test_orphans_are_reaped_at_startup_even_without_a_guardian | integration.test_memory_real :: test_orphans_are_reaped_at_startup_even_without_a_guardian | ported — skips |
| integration/test_memory_real.py::test_failed_load_leaves_no_process | integration.test_memory_real :: test_failed_load_leaves_no_process | ported — skips |
| integration/test_memory_real.py::test_context_window_can_be_changed_mid_conversation | integration.test_memory_real :: test_context_window_can_be_changed_mid_conversation | ported — skips |
| integration/test_memory_real.py::test_ollama_models_are_unloaded_through_keep_alive_and_the_unload_call | integration.test_memory_real :: test_ollama_models_are_unloaded_through_keep_alive_and_the_unload_call | ported — passes |
| integration/test_memory_real.py::test_lmstudio_models_are_unloaded_through_its_api_and_ttl | integration.test_memory_real :: test_lmstudio_models_are_unloaded_through_its_api_and_ttl | ported — passes |
| integration/test_memory_real.py::test_remote_embedding_models_are_unloaded_too | integration.test_memory_real :: test_remote_embedding_models_are_unloaded_too | ported — passes |
| integration/test_memory_real.py::test_mlx_memory_really_falls_after_unload | integration.test_memory_real :: test_mlx_memory_really_falls_after_unload | ported — skips |
| integration/test_modelsx_server.py::test_feature_loaded_and_fit | integration.test_modelsx_server :: test_feature_loaded_and_fit | ported — passes |
| integration/test_modelsx_server.py::test_settings_admin_only_and_validated | integration.test_modelsx_server :: test_settings_admin_only_and_validated | ported — passes |
| integration/test_modelsx_server.py::test_route | integration.test_modelsx_server :: test_route | ported — passes |
| integration/test_modelsx_server.py::test_arena_blind_vote_and_isolation | integration.test_modelsx_server :: test_arena_blind_vote_and_isolation | ported — passes |
| integration/test_modelsx_server.py::test_notes_per_user | integration.test_modelsx_server :: test_notes_per_user | ported — passes |
| integration/test_modelsx_server.py::test_template_render_and_admin_paths | integration.test_modelsx_server :: test_template_render_and_admin_paths | ported — passes |
| integration/test_modelsx_server.py::test_real_benchmark_template_lora_and_calibration | integration.test_modelsx_server :: test_real_benchmark_template_lora_and_calibration | ported — skips |
| integration/test_protect_bundle.py::test_no_own_source_in_bundle | integration.test_protect_bundle :: test_no_own_source_in_bundle | ported — skips |
| integration/test_protect_bundle.py::test_docstrings_and_comments_are_not_in_the_binaries | integration.test_protect_bundle :: test_docstrings_and_comments_are_not_in_the_binaries | ported — skips |
| integration/test_protect_bundle.py::test_signature_still_verifies | integration.test_protect_bundle :: test_signature_still_verifies | ported — skips |
| integration/test_protect_bundle.py::test_health_page_static_and_features | integration.test_protect_bundle :: test_health_page_static_and_features | ported — skips |
| integration/test_protect_bundle.py::test_chat_run_streams_to_the_end | integration.test_protect_bundle :: test_chat_run_streams_to_the_end | ported — skips |
| integration/test_protect_bundle.py::test_agent_knowledge_upload_and_search | integration.test_protect_bundle :: test_agent_knowledge_upload_and_search | ported — skips |
| integration/test_protect_bundle.py::test_one_route_per_feature_module_and_settings_data | integration.test_protect_bundle :: test_one_route_per_feature_module_and_settings_data | ported — skips |
| integration/test_protect_bundle.py::test_in_place_restart_reexecs_the_launcher | integration.test_protect_bundle :: test_in_place_restart_reexecs_the_launcher | ported — skips |
| integration/test_protect_bundle.py::test_launchers_run_native_programs | integration.test_protect_bundle :: test_launchers_run_native_programs | ported — skips |
| integration/test_protect_bundle.py::test_server_mode_login_and_roles | integration.test_protect_bundle :: test_server_mode_login_and_roles | ported — skips |
| integration/test_protect_bundle.py::test_browser_pages_without_console_errors | integration.test_protect_bundle :: test_browser_pages_without_console_errors | ported — skips |
| integration/test_publish.py::test_publish_unpublish_and_versions | integration.test_publish :: test_publish_unpublish_and_versions | ported — passes |
| integration/test_publish.py::test_unpublished_agent_answers_404_everywhere | integration.test_publish :: test_unpublished_agent_answers_404_everywhere | ported — passes |
| integration/test_publish.py::test_slug_rules | integration.test_publish :: test_slug_rules | ported — passes |
| integration/test_publish.py::test_key_secret_shown_once_and_listed_by_prefix | integration.test_publish :: test_key_secret_shown_once_and_listed_by_prefix | ported — passes |
| integration/test_publish.py::test_rotate_revoke_and_expiry | integration.test_publish :: test_rotate_revoke_and_expiry | ported — passes |
| integration/test_publish.py::test_origins_cors_and_preflight | integration.test_publish :: test_origins_cors_and_preflight | ported — passes |
| integration/test_publish.py::test_rate_limit_and_daily_quota | integration.test_publish :: test_rate_limit_and_daily_quota | ported — passes |
| integration/test_publish.py::test_conversation_is_bound_to_key_and_end_user | integration.test_publish :: test_conversation_is_bound_to_key_and_end_user | ported — passes |
| integration/test_publish.py::test_streaming_and_openai_surface | integration.test_publish :: test_streaming_and_openai_surface | ported — passes |
| integration/test_publish.py::test_host_tools_need_an_admin | integration.test_publish :: test_host_tools_need_an_admin | ported — passes |
| integration/test_publish.py::test_feedback_overview_and_sessions | integration.test_publish :: test_feedback_overview_and_sessions | ported — passes |
| integration/test_publish.py::test_icon_upload_sanitises_svg_and_reencodes_png | integration.test_publish :: test_icon_upload_sanitises_svg_and_reencodes_png | ported — passes |
| integration/test_publish.py::test_other_accounts_cannot_touch_publishing | integration.test_publish :: test_other_accounts_cannot_touch_publishing | ported — passes |
| integration/test_publish.py::test_web_key_reaches_only_the_published_surface | integration.test_publish :: test_web_key_reaches_only_the_published_surface | ported — passes |
| integration/test_publish.py::test_hosted_page_needs_a_page_key_and_uses_session_tokens | integration.test_publish :: test_hosted_page_needs_a_page_key_and_uses_session_tokens | ported — passes |
| integration/test_publish.py::test_embed_frame_is_limited_to_the_widget_keys_origins | integration.test_publish :: test_embed_frame_is_limited_to_the_widget_keys_origins | ported — passes |
| integration/test_publish_smoke.py::test_publish_creates_a_live_version | integration.test_publish_smoke :: test_publish_creates_a_live_version | ported — passes |
| integration/test_publish_smoke.py::test_chat_with_server_side_conversation_state | integration.test_publish_smoke :: test_chat_with_server_side_conversation_state | ported — passes |
| integration/test_publish_smoke.py::test_a_web_key_is_required_and_only_listed_origins_may_call_from_a_browser | integration.test_publish_smoke :: test_a_web_key_is_required_and_only_listed_origins_may_call_from_a_browser | ported — passes |
| integration/test_publish_smoke.py::test_openai_compatible_surface_uses_the_agent_as_the_model | integration.test_publish_smoke :: test_openai_compatible_surface_uses_the_agent_as_the_model | ported — passes |
| integration/test_publish_smoke.py::test_conversations_are_recorded_under_the_agent_with_key_and_end_user | integration.test_publish_smoke :: test_conversations_are_recorded_under_the_agent_with_key_and_end_user | ported — passes |
| integration/test_publish_smoke.py::test_draft_edits_do_not_change_the_live_agent_until_republished | integration.test_publish_smoke :: test_draft_edits_do_not_change_the_live_agent_until_republished | ported — passes |
| integration/test_publish_smoke.py::test_hosted_page_is_404_without_a_page_key | integration.test_publish_smoke :: test_hosted_page_is_404_without_a_page_key | ported — passes |
| integration/test_rules.py::test_rules_crud_and_isolation | integration.test_rules :: test_rules_crud_and_isolation | ported — passes |
| integration/test_rules.py::test_global_deny_refuses_without_asking_and_audit_is_per_account | integration.test_rules :: test_global_deny_refuses_without_asking_and_audit_is_per_account | ported — passes |
| integration/test_rules.py::test_offline_is_admin_only | integration.test_rules :: test_offline_is_admin_only | ported — passes |
| integration/test_runs_server.py::test_tools_off_run_done_and_reattach_replays | integration.test_runs_server :: test_tools_off_run_done_and_reattach_replays | ported — passes |
| integration/test_runs_server.py::test_survives_disconnect_waits_for_approval_in_inbox | integration.test_runs_server :: test_survives_disconnect_waits_for_approval_in_inbox | ported — passes |
| integration/test_runs_server.py::test_cancel_retry_delete_and_list_filters | integration.test_runs_server :: test_cancel_retry_delete_and_list_filters | ported — passes |
| integration/test_runs_server.py::test_batch_with_csv_inputs_and_export | integration.test_runs_server :: test_batch_with_csv_inputs_and_export | ported — passes |
| integration/test_runs_server.py::test_schedule_fires_non_interactive_and_history | integration.test_runs_server :: test_schedule_fires_non_interactive_and_history | ported — passes |
| integration/test_runs_server.py::test_restart_marks_running_run_interrupted | integration.test_runs_server :: test_restart_marks_running_run_interrupted | ported — passes |
| integration/test_runs_server.py::test_server_mode_isolation | integration.test_runs_server :: test_server_mode_isolation | ported — passes |
| integration/test_selftools_server.py::test_chat_run_creates_and_updates_an_agent_after_approval | integration.test_selftools_server :: test_chat_run_creates_and_updates_an_agent_after_approval | ported — passes |
| integration/test_selftools_server.py::test_mcp_switches | integration.test_selftools_server :: test_mcp_switches | ported — passes |
| integration/test_selftools_server.py::test_server_mode_roles_and_isolation | integration.test_selftools_server :: test_server_mode_roles_and_isolation | ported — passes |
| integration/test_selftools_server.py::test_chat_run_generation_asks_first | integration.test_selftools_server :: test_chat_run_generation_asks_first | re-specified 2026-12-10 — passes |
| integration/test_selftools_server.py::test_server_mode_generation_isolation_web_keys_and_published | integration.test_selftools_server :: test_server_mode_generation_isolation_web_keys_and_published | re-specified 2026-12-10 — passes |
| integration/test_smoke_real_model.py::test_real_model_chat_tool_api_and_idle_unload | integration.test_smoke_real_model :: test_real_model_chat_tool_api_and_idle_unload | ported — skips |
| integration/test_studiotest_server.py::test_test_pane_traces_and_stays_out_of_chats_and_metrics | integration.test_studiotest_server :: test_test_pane_traces_and_stays_out_of_chats_and_metrics | ported — passes |
| integration/test_studiotest_server.py::test_suite_against_draft_and_published_version_with_history | integration.test_studiotest_server :: test_suite_against_draft_and_published_version_with_history | ported — passes |
| integration/test_studiotest_server.py::test_guardrails_on_the_web_key_api_and_recorded | integration.test_studiotest_server :: test_guardrails_on_the_web_key_api_and_recorded | ported — passes |
| integration/test_studiotest_server.py::test_environments_promote_rollback_and_variables | integration.test_studiotest_server :: test_environments_promote_rollback_and_variables | ported — passes |
| integration/test_studiotest_server.py::test_templates_and_solutions | integration.test_studiotest_server :: test_templates_and_solutions | ported — passes |
| integration/test_studiotest_server.py::test_isolation_and_roles | integration.test_studiotest_server :: test_isolation_and_roles | ported — passes |
| integration/test_studiotest_server.py::test_trace_records_knowledge_bases_files_and_citations | integration.test_studiotest_server :: test_trace_records_knowledge_bases_files_and_citations | ported — passes |
| integration/test_studiotest_server.py::test_role_rules_for_talking_and_traces | integration.test_studiotest_server :: test_role_rules_for_talking_and_traces | ported — passes |
| integration/test_threed_real.py::test_image_to_3d_real | — | dropped: 3-D generation is removed (NOPY.md); also a real-model test |
| integration/test_threed_server.py::test_status_and_setup_roles | — | dropped: 3-D generation is removed until a C++ engine exists (NOPY.md) |
| integration/test_threed_server.py::test_upload_job_files_and_isolation | — | dropped: 3-D generation is removed until a C++ engine exists (NOPY.md) |
| integration/test_threed_server.py::test_bad_input | — | dropped: 3-D generation is removed until a C++ engine exists (NOPY.md) |
| integration/test_threed_server.py::test_text_to_3d_two_steps_and_gallery_source | — | dropped: 3-D generation is removed until a C++ engine exists (NOPY.md) |
| integration/test_threed_server.py::test_cancel | — | dropped: 3-D generation is removed until a C++ engine exists (NOPY.md) |
| integration/test_tls.py::test_healthz_over_https_with_hsts | integration.test_tls :: test_healthz_over_https_with_hsts | ported — passes |
| integration/test_tls.py::test_readyz_over_https | integration.test_tls :: test_readyz_over_https | ported — passes |
| integration/test_tls.py::test_login_page_sets_secure_host_prefixed_cookies | integration.test_tls :: test_login_page_sets_secure_host_prefixed_cookies | ported — passes |
| integration/test_tls.py::test_password_sign_in_sets_secure_session_cookie | integration.test_tls :: test_password_sign_in_sets_secure_session_cookie | ported — passes |
| integration/test_tls.py::test_plain_http_is_not_served | integration.test_tls :: test_plain_http_is_not_served | ported — passes |
| integration/test_tls.py::test_old_tls_versions_are_refused | integration.test_tls :: test_old_tls_versions_are_refused | ported — passes |
| integration/test_tls.py::test_the_plain_http_port_only_redirects | integration.test_tls :: test_the_plain_http_port_only_redirects | ported — passes |
| integration/test_tls.py::test_plain_http_to_the_https_port_gets_nothing | integration.test_tls :: test_plain_http_to_the_https_port_gets_nothing | ported — passes |
| integration/test_videogen_real.py::test_wan21_t2v_13b | — | not ported: real Wan / LTX models on stable-diffusion.cpp (real models never run in this suite); open item |
| integration/test_videogen_real.py::test_wan22_ti2v_5b_text_to_video | — | not ported: real Wan / LTX models on stable-diffusion.cpp (real models never run in this suite); open item |
| integration/test_videogen_real.py::test_wan22_ti2v_5b_image_to_video | — | not ported: real Wan / LTX models on stable-diffusion.cpp (real models never run in this suite); open item |
| integration/test_videogen_real.py::test_ltx25_q4_text_to_video_with_sound | — | not ported: real Wan / LTX models on stable-diffusion.cpp (real models never run in this suite); open item |
| integration/test_videogen_server.py::test_status_and_model_browser | integration.test_videogen_server :: test_status_and_model_browser | re-specified 2026-12-10 — passes |
| integration/test_videogen_server.py::test_job_progress_gallery_and_isolation | integration.test_videogen_server :: test_job_progress_gallery_and_isolation | ported — passes |
| integration/test_videogen_server.py::test_first_frame_from_own_gallery_only | integration.test_videogen_server :: test_first_frame_from_own_gallery_only | ported — passes |
| integration/test_videogen_server.py::test_cancel_and_bad_input | integration.test_videogen_server :: test_cancel_and_bad_input | ported — passes |
| integration/test_videogen_server.py::test_setup_is_admin_only | integration.test_videogen_server :: test_setup_is_admin_only | ported — passes |
| integration/test_workspace.py::test_feature_loaded | integration.test_workspace :: test_feature_loaded | ported — passes |
| integration/test_workspace.py::test_projects_isolation_and_working_directory | integration.test_workspace :: test_projects_isolation_and_working_directory | ported — passes |
| integration/test_workspace.py::test_memory_routes_and_isolation | integration.test_workspace :: test_memory_routes_and_isolation | ported — passes |
| integration/test_workspace.py::test_memory_tool_in_a_chat_is_per_account | integration.test_workspace :: test_memory_tool_in_a_chat_is_per_account | ported — passes |
| integration/test_workspace.py::test_skills_and_commands | integration.test_workspace :: test_skills_and_commands | ported — passes |
| integration/test_workspace.py::test_hooks_admin_only_and_audited | integration.test_workspace :: test_hooks_admin_only_and_audited | ported — passes |
| integration/test_workspace.py::test_delete_project_keeps_chats | integration.test_workspace :: test_delete_project_keeps_chats | ported — passes |
| deploy/test_docker_deploy.py::test_static_files_parse | — | dropped: Docker deployment is removed (the C++ core is macOS-only; lead, 2026-12-10) |
| deploy/test_docker_deploy.py::test_docker_end_to_end | — | dropped: Docker deployment is removed (the C++ core is macOS-only; lead, 2026-12-10) |

## Fixed and re-specified (builder fixes, 2026-12-10)

Product fixes (tests unchanged): the interpreter's `fs.list` lists only the job folder and refuses any other argument
(and the Seatbelt profile reads only the program, the job folder, system code, ICU and time zones); the server's path
form keeps decoded control characters other than NUL, so `/auth/oidc/x%0A…/callback` is a 404 with one escaped
"single sign-on failed" line; a well-formed P-384 signature is `bad_signature`; the providers' ticker sweeps every
5 s as Python's reap loop did (remote embedding models get `keep_alive: 0` when idle); docs/SECURITY.md regenerated
with astrala-route-table (it goes stale again whenever routes are removed: rerun `astrala-route-table --write`).

Re-specified (spec changed with the no-Python app): test_engines_server (engines ship with the app: component list,
link-only / "ships with Astrala" refusals, runtime "bundled" only); test_selftools_server and test_selftools_policy
(image generation with the fake sd-cli instead of speech; the create area has no speech or 3-D tool); test_api and
test_isolation (custom tools are JavaScript; Python tool code is refused with 400); test_videogen_server (current
Wan 2.1 / 2.2 and LTX families listed, the two small Wan bundles installed). The custom_tool helper was found
correctly (<exe>/../../helpers in a build, Contents/Helpers in the bundle); the old message came from a build without
the helper programs.

Re-specified by builder finalize (2026-12-10): `integration.test_media` — there is no TTS setting any more (the keys are
dropped, `tts` in /api/media/status is unavailable with no voice, /v1/audio/speech without a model answers 503); remote
speech works when the request names the endpoint model (`ollama::tts-1`), for a session and a personal API key.

Adaptations made to follow the owner's changes (not weakenings): fake Hugging Face hubs are created in
`<data>/models/hub` and the fake `sd-cli` is found through `ASTRALA_ENGINES_DIR` (imagegen, videogen);
`python_run` → `javascript_run` (mcpx, round5_exec); the interpreter profile has no Python roots (round5_exec);
`/api/modelsx/convert` expects 404 (MLX conversion removed; modelsx); the fakes are installed as
`<ASTRALA_ENGINES_DIR>/astrala-engine` and take the tool from argv[1]; imagegen_real finds the engine with
`platform::engine_program()`; dropped MLX tests: model_safety `test_mlx_*` (2), memory_real `test_mlx_memory_really_falls_after_unload`;
the MCP stdio bridge is `<build>/src/clitools/astrala-mcp-stdio`.
