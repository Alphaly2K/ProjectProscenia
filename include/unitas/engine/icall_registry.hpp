#pragma once

#include "unitas/core/result.hpp"
#include "unitas/script_abi/unitas_script_host.h"

namespace unitas {

class SceneWorld;

// Binds Unitas core internal calls onto any script host implementing the pure C11 ABI.
struct CoreIcallContext {
    SceneWorld* world = nullptr;
    float time_seconds = 0.0f;
    float delta_time_seconds = 0.0f;
    float fixed_delta_time_seconds = 1.0f / 50.0f;
    float time_scale = 1.0f;
    uint64_t frame_count = 0;
};

[[nodiscard]] Result<void> register_core_icalls(unitas_script_host_t* host,
                                                CoreIcallContext* context);

} // namespace unitas
