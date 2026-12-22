#pragma once

#include "proscenia/core/result.hpp"
#include "proscenia/script_abi/proscenia_script_host.h"

namespace proscenia {

class SceneWorld;

// Binds Proscenia core internal calls onto any script host implementing the pure C11 ABI.
struct CoreIcallContext {
    SceneWorld* world = nullptr;
    float time_seconds = 0.0f;
    float delta_time_seconds = 0.0f;
    float fixed_delta_time_seconds = 1.0f / 50.0f;
    float time_scale = 1.0f;
    uint64_t frame_count = 0;
};

[[nodiscard]] Result<void> register_core_icalls(proscenia_script_host_t* host,
                                                CoreIcallContext* context);

} // namespace proscenia
