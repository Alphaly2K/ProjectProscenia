#pragma once

#include "proscenia/assets/asset_database.hpp"
#include "proscenia/core/result.hpp"
#include "proscenia/engine/scene_world.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>

namespace proscenia {

struct SceneLoadStats {
    size_t game_objects = 0;
    size_t transforms = 0;
    size_t rect_transforms = 0;
    size_t cameras = 0;
    size_t behaviours = 0;
    size_t unresolved_scripts = 0;
    size_t decode_errors = 0;
    std::unordered_map<int64_t, InstanceId> go_map; // scene path_id -> SceneWorld InstanceId
};

// Loads a SerializedFile scene (e.g. "level0") via AssetDatabase into SceneWorld without
// invoking any scripting VM yet (BehaviourSlots receive resolved assembly/class names).
[[nodiscard]] Result<SceneLoadStats> load_scene_into_world(AssetDatabase& db,
                                                           const std::string& scene_file_name,
                                                           SceneWorld& world);

} // namespace proscenia
