// Port of tests/security/test_round6_supply.py (slice X5): round 6 security fixes, area `supply`.
//
// S1  a data-only model folder must not run code through an unsandboxed chat template
// S4  the pinned llama.cpp archive is checked against a digest in the source, not one from the network
// S5  the folder scan fails closed (bad config, directory links, dot-folders, pickle content behind a safe name)
// S6  the pickle guard covers _pickle, pickle._Unpickler and other threads
// S7  an older signed update feed is refused (issue time, expiry, highest accepted version remembered)
// S8  mlx-audio is pinned wherever requirements are declared
// S9  conversion fetches no code and runs isolated from its working folder
// hub speech plan keeps the download filter
//
// Every test of the Python file calls functions of the old Python app (or inspects Python libraries) directly, none
// drives the server. They are kept here under the same names and skipped with the C++ unit test that covers the
// same behaviour, or with the reason the check has no C++ counterpart; cpp/docs/status/conformance_x5.md has the
// table and the requests.
#include <string>

#include "kit/kit.hpp"

using namespace astrala::kit;

namespace {

#define COVERED_BY(name, where) \
    TEST(name) { skip("unit test of the Python app; C++ coverage: " where); }
#define NOT_APPLICABLE(name, why) \
    TEST(name) { skip("checks Python-only machinery; no C++ counterpart: " why); }

// S1
COVERED_BY(test_s1_hostile_processor_template_runs_nothing,
           "none yet: the C++ Jinja interpreter (NP-05) has no Python object model, but a test that "
           "\"{{ cycler.__init__.__globals__.os.system(...) }}\" in processor_config.json renders to an error and runs "
           "nothing is requested from jinja / engine (vision processor path)")
NOT_APPLICABLE(test_s1_processor_apply_chat_template_never_called,
               "there is no processor or transformers renderer; every chat template goes through the one C++ Jinja "
               "interpreter (cpp/tests/jinja)")
NOT_APPLICABLE(test_s1_unsandboxed_renderers_in_libraries_are_known,
               "scans mlx_vlm / mlx_lm / mlx_audio Python sources, which the C++ product does not contain")
// S5
COVERED_BY(test_s5_clean_folder_still_passes,
           "cpp/tests/feat_localmodels/units_test.cpp safety_s5_clean_folder_still_passes")
PARAM_TEST(test_s5_scan_fails_closed, std::string,
           {{"big-config", "big-config"}, {"bad-config", "bad-config"}, {"bom-model-file", "bom-model-file"},
            {"dirlink", "dirlink"}, {"hidden", "hidden"}, {"pickle-content", "pickle-content"},
            {"zip-content", "zip-content"}}) {
    skip("unit test of the Python app; C++ coverage: cpp/tests/feat_localmodels/units_test.cpp safety_s5_scan_fails_closed, "
         "safety_s5_messages (cases big-config, bad-config, bom-model-file, dirlink, hidden, pickle-content, zip-content)");
}
COVERED_BY(test_s5_single_file_content, "cpp/tests/feat_localmodels/units_test.cpp safety_single_files")
// S6
NOT_APPLICABLE(test_s6_guard_covers_every_unpickler,
               "the C++ product has no unpickler at all (safetensors and GGUF only); pickle content is refused by the "
               "folder scan: cpp/tests/feat_localmodels/units_test.cpp safety_strict_refuses_pickle_code_and_remote_code")
// S4
COVERED_BY(test_s4_llama_pin_digest_is_in_the_source_not_from_the_network,
           "cpp/tests/feat_appmgmt/engines_test.cpp engines_setup_llama_test_pin, engines_maintainer_install_cases")
// S7
COVERED_BY(test_s7_older_signed_feed_is_refused,
           "cpp/tests/feat_helpers/appupdate_test.cpp appupdate_check_fresh_rules, appupdate_updater_flow")
COVERED_BY(test_s7_expired_future_and_missing_issue_time,
           "cpp/tests/feat_helpers/appupdate_test.cpp appupdate_check_fresh_rules, appupdate_feed_parsing_matches_python")
COVERED_BY(test_s7_tool_sets_issue_time_and_expiry,
           "partly cpp/tests/buildtools/ed25519_sign_test.cpp ed25519_sign_is_accepted_by_the_app_verifier_and_tampering_is_refused; "
           "a test that astrala-sign-update-feed sets issued / expires (30 days) is requested from buildtools (NP-07)")
// S8
NOT_APPLICABLE(test_s8_requirements_pin_mlx_audio_and_direct_imports,
               "requirements*.txt pin Python packages; MLX is removed and the C++ build links only system libraries "
               "(NOPY.md)")
// S9
NOT_APPLICABLE(test_s9_converter_is_isolated_and_fetches_no_code,
               "MLX conversion is removed (NOPY.md); there is no converter left to isolate")
// hub speech plan
PARAM_TEST(test_hub_speech_plan_keeps_the_download_filter, std::string, {{"tts", "tts"}, {"stt", "stt"}}) {
    skip("unit test of the Python app; C++ coverage: cpp/tests/feat_localmodels/units_test.cpp safety_file_kinds "
         "(downloadable), cpp/tests/feat_localmodels/hub_test.cpp hub_repo_pins_and_plans (a plan never contains code or "
         "pickle files; the speech-classified plan is requested from feat_localmodels)");
}

#undef COVERED_BY
#undef NOT_APPLICABLE

}   // namespace

KIT_MAIN
