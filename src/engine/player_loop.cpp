#include "proscenia/engine/player_loop.hpp"

#include "proscenia/core/log.hpp"

#include <string>

namespace proscenia {

PlayerLoop::PlayerLoop(SceneWorld& world, CoreIcallContext& time_ctx) noexcept
    : world_(world), time_ctx_(time_ctx) {}

Result<void> PlayerLoop::invoke_lifecycle(BehaviourSlot& slot, proscenia_vm_method_t method) {
    if (!host_ || !host_->vtable || !host_->vtable->invoke_method ||
        method == PROSCENIA_VM_HANDLE_NULL) {
        return Result<void>::ok();
    }
    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
    if (slot.vm_handle != PROSCENIA_VM_HANDLE_NULL && host_->vtable->resolve_handle) {
        const auto st = host_->vtable->resolve_handle(host_, slot.vm_handle, &obj);
        if (st != PROSCENIA_SCRIPT_OK) {
            return Result<void>::fail(ErrorCode::ScriptError, "Failed to resolve behaviour handle");
        }
    }
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    proscenia_value_t result{};
    const auto st = host_->vtable->invoke_method(host_, method, obj, 0, nullptr, &result, &err);
    if (st != PROSCENIA_SCRIPT_OK) {
        return Result<void>::fail(ErrorCode::ScriptError,
                                  err_buf[0] != '\0' ? std::string(err_buf)
                                                     : "Lifecycle invocation failed");
    }
    return Result<void>::ok();
}

void PlayerLoop::release_vm_handle(BehaviourSlot& slot) {
    if (host_ && host_->vtable && host_->vtable->release_handle &&
        slot.vm_handle != PROSCENIA_VM_HANDLE_NULL) {
        host_->vtable->release_handle(host_, slot.vm_handle);
        slot.vm_handle = PROSCENIA_VM_HANDLE_NULL;
    }
}

void PlayerLoop::dispatch_initialization() {
    const auto ids = world_.behaviour_ids();
    // Phase 1: Awake + OnEnable for newly active behaviours.
    for (InstanceId id : ids) {
        auto* slot = world_.find_behaviour(id);
        if (!slot) continue;
        const bool active = slot->enabled && world_.active_in_hierarchy(slot->owner_go);
        if (active && !slot->awake_called) {
            slot->awake_called = true;
            if (auto r = invoke_lifecycle(*slot, slot->awake_method); !r) {
                log_message(LogLevel::Error, r.error().message);
            }
        }
        const bool active_after_awake = slot->enabled && world_.active_in_hierarchy(slot->owner_go);
        if (active_after_awake && !slot->on_enable_active) {
            slot->on_enable_active = true;
            if (auto r = invoke_lifecycle(*slot, slot->on_enable_method); !r) {
                log_message(LogLevel::Error, r.error().message);
            }
        } else if (!active_after_awake && slot->on_enable_active) {
            slot->on_enable_active = false;
            if (auto r = invoke_lifecycle(*slot, slot->on_disable_method); !r) {
                log_message(LogLevel::Error, r.error().message);
            }
        }
    }
    // Phase 2: Start once for active behaviours that completed Awake.
    for (InstanceId id : ids) {
        auto* slot = world_.find_behaviour(id);
        if (!slot) continue;
        const bool active = slot->enabled && world_.active_in_hierarchy(slot->owner_go);
        if (active && slot->awake_called && !slot->start_called) {
            slot->start_called = true;
            if (auto r = invoke_lifecycle(*slot, slot->start_method); !r) {
                log_message(LogLevel::Error, r.error().message);
            }
        }
    }
}

void PlayerLoop::dispatch_fixed_updates() {
    const float step = time_ctx_.fixed_delta_time_seconds;
    uint32_t substeps = 0;
    constexpr uint32_t kMaxSubsteps = 8u;
    while (fixed_accumulator_ >= step && substeps < kMaxSubsteps) {
        fixed_accumulator_ -= step;
        ++substeps;
        dispatch_method_for_active(&BehaviourSlot::fixed_update_method);
    }
}

void PlayerLoop::dispatch_method_for_active(proscenia_vm_method_t BehaviourSlot::*member) {
    const auto ids = world_.behaviour_ids();
    for (InstanceId id : ids) {
        auto* slot = world_.find_behaviour(id);
        if (!slot || !slot->enabled || !world_.active_in_hierarchy(slot->owner_go)) {
            continue;
        }
        if (auto r = invoke_lifecycle(*slot, slot->*member); !r) {
            log_message(LogLevel::Error, r.error().message);
        }
    }
}

Result<void> PlayerLoop::step_frame(float delta_seconds) {
    if (delta_seconds < 0.0f) {
        delta_seconds = 0.0f;
    }
    time_ctx_.delta_time_seconds = delta_seconds;
    time_ctx_.time_seconds += delta_seconds;
    ++time_ctx_.frame_count;
    fixed_accumulator_ += delta_seconds;

    dispatch_initialization();
    dispatch_fixed_updates();
    dispatch_method_for_active(&BehaviourSlot::update_method);
    dispatch_method_for_active(&BehaviourSlot::late_update_method);

    // Emit OnDisable/OnDestroy for behaviours queued for deferred destroy before removing records.
    const auto ids = world_.behaviour_ids();
    for (InstanceId id : ids) {
        const auto* rec = world_.objects().find(id);
        auto* slot = world_.find_behaviour(id);
        if (!rec || !slot || !rec->pending_destroy) {
            continue;
        }
        if (slot->on_enable_active) {
            slot->on_enable_active = false;
            if (auto r = invoke_lifecycle(*slot, slot->on_disable_method); !r) {
                log_message(LogLevel::Error, r.error().message);
            }
        }
        if (slot->awake_called) {
            if (auto r = invoke_lifecycle(*slot, slot->on_destroy_method); !r) {
                log_message(LogLevel::Error, r.error().message);
            }
        }
        release_vm_handle(*slot);
    }
    (void)world_.flush_destroys();
    return Result<void>::ok();
}

} // namespace proscenia
