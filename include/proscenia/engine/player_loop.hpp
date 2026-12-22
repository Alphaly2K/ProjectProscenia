#pragma once

#include "proscenia/core/result.hpp"
#include "proscenia/engine/icall_registry.hpp"
#include "proscenia/engine/scene_world.hpp"
#include "proscenia/script_abi/proscenia_script_host.h"

namespace proscenia {

// Executes frame lifecycle phases in documented Unity order:
//   Awake / OnEnable -> Start -> FixedUpdate (0..N) -> Update -> LateUpdate -> Flush Destroys
// (OnDisable / OnDestroy invoked when behaviours are disabled or flushed).
class PlayerLoop {
public:
    explicit PlayerLoop(SceneWorld& world, CoreIcallContext& time_ctx) noexcept;

    void set_script_host(proscenia_script_host_t* host) noexcept { host_ = host; }
    void set_fixed_timestep(float seconds) noexcept {
        time_ctx_.fixed_delta_time_seconds = seconds > 0.0001f ? seconds : (1.0f / 50.0f);
    }

    [[nodiscard]] Result<void> step_frame(float delta_seconds);

private:
    [[nodiscard]] Result<void> invoke_lifecycle(BehaviourSlot& slot, proscenia_vm_method_t method);
    void dispatch_initialization();
    void dispatch_fixed_updates();
    void dispatch_method_for_active(proscenia_vm_method_t BehaviourSlot::*member);
    void release_vm_handle(BehaviourSlot& slot);

    SceneWorld& world_;
    CoreIcallContext& time_ctx_;
    proscenia_script_host_t* host_ = nullptr;
    float fixed_accumulator_ = 0.0f;
};

} // namespace proscenia
