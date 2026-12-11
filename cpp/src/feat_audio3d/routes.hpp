// The routes of the audio features (astrala/features/audiogen.py, audioin.py; 3-D generation was removed 2026-12-10) and the state they share.
#pragma once

#include <memory>

#include "astrala/app/feature.hpp"

#include "audiogen.hpp"
#include "audioin.hpp"

namespace astrala::feat_audio3d {

// Tests (and only tests) provide this before install to replace the engines; production uses default_engine.
struct EngineOverrides {
    audiogen::AudioEngineFn audio;
};

// One per server: created by the first install, stopped by the last shutdown.
struct State final : SpeechService, GenerationJobs {
    explicit State(app::Services& svc);
    std::shared_ptr<Setups> setups;
    std::unique_ptr<audiogen::AudioGen> audio;
    std::shared_ptr<audioin::Clips> clips;

    [[nodiscard]] Result<std::string> speak(const app::Principal& principal, std::string_view model_id,
                                            std::string_view text, std::string_view voice, double timeout) override;
    [[nodiscard]] Json admin_list() const override;
    [[nodiscard]] Status admin_cancel(std::string_view kind, std::string_view job_id) override;
};

// Finds or creates the state and provides SpeechService, GenerationJobs and AudioInput.
[[nodiscard]] Result<std::shared_ptr<State>> state(app::Services& svc);

Status install_audiogen(app::Routes& routes, app::Services& svc);
Status install_audioin(app::Routes& routes, app::Services& svc);

}   // namespace astrala::feat_audio3d
