#include "proscenia/engine/icall_registry.hpp"

#include "proscenia/engine/scene_world.hpp"

#include <cstdio>
#include <string>

namespace proscenia {

namespace {

void write_err(proscenia_error_buf_t* out_err, const char* msg) noexcept {
    if (!out_err || !out_err->data || out_err->capacity == 0) {
        return;
    }
    std::snprintf(out_err->data, out_err->capacity, "%s", msg ? msg : "unknown error");
}

proscenia_script_status_t icall_go_create(void* ud, proscenia_script_host_t*, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || !out_res) {
        write_err(out_err, "invalid GameObject::Create context");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    std::string name = "GameObject";
    if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
        name.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
    }
    out_res->kind = PROSCENIA_VAL_U64;
    out_res->as.u64 = ctx->world->create_game_object(std::move(name));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_go_set_active(void* ud, proscenia_script_host_t*, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                                           proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || argc < 2 || argv[0].kind != PROSCENIA_VAL_U64 ||
        argv[1].kind != PROSCENIA_VAL_BOOL) {
        write_err(out_err, "expected (u64 go_id, bool active)");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    ctx->world->set_active(argv[0].as.u64, argv[1].as.b != 0);
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_VOID;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_go_active_in_hierarchy(void* ud, proscenia_script_host_t*, uint32_t argc,
                                                    const proscenia_value_t* argv,
                                                    proscenia_value_t* out_res,
                                                    proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || !out_res || argc < 1 || argv[0].kind != PROSCENIA_VAL_U64) {
        write_err(out_err, "expected (u64 go_id)");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = PROSCENIA_VAL_BOOL;
    out_res->as.b = ctx->world->active_in_hierarchy(argv[0].as.u64) ? 1 : 0;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_go_get_transform(void* ud, proscenia_script_host_t*, uint32_t argc,
                                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                                              proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || !out_res || argc < 1 || argv[0].kind != PROSCENIA_VAL_U64) {
        write_err(out_err, "expected (u64 go_id)");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const auto* tr = ctx->world->transform_of(argv[0].as.u64);
    out_res->kind = PROSCENIA_VAL_U64;
    out_res->as.u64 = tr ? tr->id : kNullInstanceId;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_tr_set_local_pos(void* ud, proscenia_script_host_t*, uint32_t argc,
                                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                                              proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || argc < 2 || argv[0].kind != PROSCENIA_VAL_U64 ||
        argv[1].kind != PROSCENIA_VAL_VEC3) {
        write_err(out_err, "expected (u64 transform_id, vec3 pos)");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    ctx->world->set_local_position(argv[0].as.u64,
                                   Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z});
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_VOID;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_tr_get_world_pos(void* ud, proscenia_script_host_t*, uint32_t argc,
                                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                                              proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || !out_res || argc < 1 || argv[0].kind != PROSCENIA_VAL_U64) {
        write_err(out_err, "expected (u64 transform_id)");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const Vec3 p = ctx->world->world_position(argv[0].as.u64);
    out_res->kind = PROSCENIA_VAL_VEC3;
    out_res->as.v3 = {p.x, p.y, p.z};
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_tr_set_parent(void* ud, proscenia_script_host_t*, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                                           proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || argc < 2 || argv[0].kind != PROSCENIA_VAL_U64 ||
        argv[1].kind != PROSCENIA_VAL_U64) {
        write_err(out_err, "expected (u64 child_tr, u64 parent_tr)");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const bool ok = ctx->world->set_parent(argv[0].as.u64, argv[1].as.u64);
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_BOOL;
        out_res->as.b = ok ? 1 : 0;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_delta(void* ud, proscenia_script_host_t*, uint32_t,
                                        const proscenia_value_t*, proscenia_value_t* out_res,
                                        proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_deltaTime context");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = PROSCENIA_VAL_F32;
    out_res->as.f32 = ctx->delta_time_seconds * ctx->time_scale;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_fixed_delta(void* ud, proscenia_script_host_t*, uint32_t,
                                                 const proscenia_value_t*,
                                                 proscenia_value_t* out_res,
                                                 proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_fixedUnscaledDeltaTime context");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = PROSCENIA_VAL_F32;
    out_res->as.f32 = ctx->fixed_delta_time_seconds;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_max_delta(void*, proscenia_script_host_t*, uint32_t,
                                               const proscenia_value_t*,
                                               proscenia_value_t* out_res,
                                               proscenia_error_buf_t*) {
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_F32;
        out_res->as.f32 = 1.0f / 3.0f;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_zero_f32(void*, proscenia_script_host_t*, uint32_t,
                                              const proscenia_value_t*,
                                              proscenia_value_t* out_res,
                                              proscenia_error_buf_t*) {
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_F32;
        out_res->as.f32 = 0.0f;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_zero_i32(void*, proscenia_script_host_t*, uint32_t,
                                              const proscenia_value_t*,
                                              proscenia_value_t* out_res,
                                              proscenia_error_buf_t*) {
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_I32;
        out_res->as.i32 = 0;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_unscaled_delta(void* ud, proscenia_script_host_t*, uint32_t,
                                                 const proscenia_value_t*, proscenia_value_t* out_res,
                                                 proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_unscaledDeltaTime context");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = PROSCENIA_VAL_F32;
    out_res->as.f32 = ctx->delta_time_seconds;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_get_scale(void* ud, proscenia_script_host_t*, uint32_t,
                                            const proscenia_value_t*, proscenia_value_t* out_res,
                                            proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_timeScale context");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = PROSCENIA_VAL_F32;
    out_res->as.f32 = ctx->time_scale;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_set_scale(void* ud, proscenia_script_host_t*, uint32_t argc,
                                            const proscenia_value_t* argv, proscenia_value_t*,
                                            proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || argc < 1 || argv[0].kind != PROSCENIA_VAL_F32) {
        write_err(out_err, "invalid Time::set_timeScale args");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    ctx->time_scale = argv[0].as.f32 >= 0.0f ? argv[0].as.f32 : 0.0f;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_frame_count(void* ud, proscenia_script_host_t*, uint32_t,
                                              const proscenia_value_t*, proscenia_value_t* out_res,
                                              proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_frameCount context");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = PROSCENIA_VAL_I32;
    out_res->as.i32 = static_cast<int32_t>(ctx->frame_count);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_now(void* ud, proscenia_script_host_t*, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_time context");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = PROSCENIA_VAL_F32;
    out_res->as.f32 = ctx->time_seconds;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_time_now_f64(void* ud, proscenia_script_host_t*, uint32_t,
                                             const proscenia_value_t*, proscenia_value_t* out_res,
                                             proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_timeAsDouble context");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = PROSCENIA_VAL_F64;
    out_res->as.f64 = static_cast<double>(ctx->time_seconds);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t icall_object_destroy(void* ud, proscenia_script_host_t*, uint32_t argc,
                                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                                            proscenia_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || argc < 1 || argv[0].kind != PROSCENIA_VAL_U64) {
        write_err(out_err, "expected (u64 go_id)");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    ctx->world->destroy_game_object_deferred(argv[0].as.u64);
    if (out_res) {
        out_res->kind = PROSCENIA_VAL_VOID;
    }
    return PROSCENIA_SCRIPT_OK;
}

struct IcallBinding {
    const char* signature;
    proscenia_icall_fn fn;
};

constexpr IcallBinding kCoreBindings[] = {
    {"UnityEngine.GameObject::Internal_CreateGameObject", icall_go_create},
    {"UnityEngine.GameObject::SetActive", icall_go_set_active},
    {"UnityEngine.GameObject::get_activeInHierarchy", icall_go_active_in_hierarchy},
    {"UnityEngine.GameObject::get_transform", icall_go_get_transform},
    {"UnityEngine.Transform::set_localPosition", icall_tr_set_local_pos},
    {"UnityEngine.Transform::get_position", icall_tr_get_world_pos},
    {"UnityEngine.Transform::SetParent", icall_tr_set_parent},
    {"UnityEngine.Time::get_deltaTime", icall_time_delta},
    {"UnityEngine.Time::get_smoothDeltaTime", icall_time_delta},
    {"UnityEngine.Time::get_unscaledDeltaTime", icall_time_unscaled_delta},
    {"UnityEngine.Time::get_fixedUnscaledDeltaTime", icall_time_fixed_delta},
    {"UnityEngine.Time::get_maximumDeltaTime", icall_time_max_delta},
    {"UnityEngine.Time::get_captureDeltaTime", icall_time_zero_f32},
    {"UnityEngine.Time::get_captureFramerate", icall_time_zero_i32},
    {"UnityEngine.Time::get_timeScale", icall_time_get_scale},
    {"UnityEngine.Time::set_timeScale", icall_time_set_scale},
    {"UnityEngine.Time::get_time", icall_time_now},
    {"UnityEngine.Time::get_unscaledTime", icall_time_now},
    {"UnityEngine.Time::get_realtimeSinceStartup", icall_time_now},
    {"UnityEngine.Time::get_fixedTime", icall_time_now},
    {"UnityEngine.Time::get_fixedUnscaledTime", icall_time_now},
    {"UnityEngine.Time::get_timeSinceLevelLoad", icall_time_now},
    {"UnityEngine.Time::get_timeAsDouble", icall_time_now_f64},
    {"UnityEngine.Time::get_unscaledTimeAsDouble", icall_time_now_f64},
    {"UnityEngine.Time::get_realtimeSinceStartupAsDouble", icall_time_now_f64},
    {"UnityEngine.Time::get_fixedTimeAsDouble", icall_time_now_f64},
    {"UnityEngine.Time::get_fixedUnscaledTimeAsDouble", icall_time_now_f64},
    {"UnityEngine.Time::get_timeSinceLevelLoadAsDouble", icall_time_now_f64},
    {"UnityEngine.Time::get_frameCount", icall_time_frame_count},
    {"UnityEngine.Object::Destroy", icall_object_destroy},
};

} // namespace

Result<void> register_core_icalls(proscenia_script_host_t* host, CoreIcallContext* context) {
    if (!host || !host->vtable || !host->vtable->register_icall || !context || !context->world) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Invalid script host or CoreIcallContext");
    }
    for (const auto& binding : kCoreBindings) {
        const auto st = host->vtable->register_icall(host, binding.signature, binding.fn, context);
        if (st != PROSCENIA_SCRIPT_OK) {
            return Result<void>::fail(
                ErrorCode::ScriptError,
                std::string("Failed to register icall: ") + binding.signature);
        }
    }
    return Result<void>::ok();
}

} // namespace proscenia
