// Routes of the features "imagegen" (108) and "videogen" (120).
// Python reference: astrala/features/imagegen.py, astrala/features/videogen.py, astrala/features/media.py
// (/v1/images/generations, /api/media/files/{fid}).
#pragma once

#include <memory>
#include <mutex>

#include "astrala/app/feature.hpp"
#include "astrala/app/services.hpp"
#include "service.hpp"

namespace astrala::feat_imagegen {

// What both features share (provided once through Services).
struct State {
    std::shared_ptr<ImageGen> image;
    std::shared_ptr<VideoGen> video;
    std::mutex setup_mu;
    Json setup = Json::object({{"state", Json("idle")}, {"detail", Json("")}, {"started", Json()}});
};
// The shared state, created (and ImageMaker provided) on first use. `hooks` apply only on creation.
[[nodiscard]] Result<std::shared_ptr<State>> state(app::Services& svc, EngineHooks hooks = {});

[[nodiscard]] Status install_imagegen(app::Routes& routes, app::Services& svc);
[[nodiscard]] Status install_videogen(app::Routes& routes, app::Services& svc);
// The hub classifier hook (image + video kinds); registered at startup.
void register_classifiers();

}   // namespace astrala::feat_imagegen
