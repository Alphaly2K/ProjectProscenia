#include "unitas/engine/icall_registry.hpp"

#include "unitas/engine/scene_world.hpp"

#include <cstdio>
#include <string>

namespace unitas {

namespace {

void write_err(unitas_error_buf_t* out_err, const char* msg) noexcept {
    if (!out_err || !out_err->data || out_err->capacity == 0) {
        return;
    }
    std::snprintf(out_err->data, out_err->capacity, "%s", msg ? msg : "unknown error");
}

unitas_script_status_t icall_go_create(void* ud, unitas_script_host_t*, uint32_t argc,
                                       const unitas_value_t* argv, unitas_value_t* out_res,
                                       unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || !out_res) {
        write_err(out_err, "invalid GameObject::Create context");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    std::string name = "GameObject";
    if (argc >= 1 && argv[0].kind == UNITAS_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
        name.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
    }
    out_res->kind = UNITAS_VAL_U64;
    out_res->as.u64 = ctx->world->create_game_object(std::move(name));
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_go_set_active(void* ud, unitas_script_host_t*, uint32_t argc,
                                           const unitas_value_t* argv, unitas_value_t* out_res,
                                           unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || argc < 2 || argv[0].kind != UNITAS_VAL_U64 ||
        argv[1].kind != UNITAS_VAL_BOOL) {
        write_err(out_err, "expected (u64 go_id, bool active)");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    ctx->world->set_active(argv[0].as.u64, argv[1].as.b != 0);
    if (out_res) {
        out_res->kind = UNITAS_VAL_VOID;
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_go_active_in_hierarchy(void* ud, unitas_script_host_t*, uint32_t argc,
                                                    const unitas_value_t* argv,
                                                    unitas_value_t* out_res,
                                                    unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || !out_res || argc < 1 || argv[0].kind != UNITAS_VAL_U64) {
        write_err(out_err, "expected (u64 go_id)");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = UNITAS_VAL_BOOL;
    out_res->as.b = ctx->world->active_in_hierarchy(argv[0].as.u64) ? 1 : 0;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_go_get_transform(void* ud, unitas_script_host_t*, uint32_t argc,
                                              const unitas_value_t* argv, unitas_value_t* out_res,
                                              unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || !out_res || argc < 1 || argv[0].kind != UNITAS_VAL_U64) {
        write_err(out_err, "expected (u64 go_id)");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const auto* tr = ctx->world->transform_of(argv[0].as.u64);
    out_res->kind = UNITAS_VAL_U64;
    out_res->as.u64 = tr ? tr->id : kNullInstanceId;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_tr_set_local_pos(void* ud, unitas_script_host_t*, uint32_t argc,
                                              const unitas_value_t* argv, unitas_value_t* out_res,
                                              unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || argc < 2 || argv[0].kind != UNITAS_VAL_U64 ||
        argv[1].kind != UNITAS_VAL_VEC3) {
        write_err(out_err, "expected (u64 transform_id, vec3 pos)");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    ctx->world->set_local_position(argv[0].as.u64,
                                   Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z});
    if (out_res) {
        out_res->kind = UNITAS_VAL_VOID;
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_tr_get_world_pos(void* ud, unitas_script_host_t*, uint32_t argc,
                                              const unitas_value_t* argv, unitas_value_t* out_res,
                                              unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || !out_res || argc < 1 || argv[0].kind != UNITAS_VAL_U64) {
        write_err(out_err, "expected (u64 transform_id)");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const Vec3 p = ctx->world->world_position(argv[0].as.u64);
    out_res->kind = UNITAS_VAL_VEC3;
    out_res->as.v3 = {p.x, p.y, p.z};
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_tr_set_parent(void* ud, unitas_script_host_t*, uint32_t argc,
                                           const unitas_value_t* argv, unitas_value_t* out_res,
                                           unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || argc < 2 || argv[0].kind != UNITAS_VAL_U64 ||
        argv[1].kind != UNITAS_VAL_U64) {
        write_err(out_err, "expected (u64 child_tr, u64 parent_tr)");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const bool ok = ctx->world->set_parent(argv[0].as.u64, argv[1].as.u64);
    if (out_res) {
        out_res->kind = UNITAS_VAL_BOOL;
        out_res->as.b = ok ? 1 : 0;
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_time_delta(void* ud, unitas_script_host_t*, uint32_t,
                                        const unitas_value_t*, unitas_value_t* out_res,
                                        unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_deltaTime context");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = UNITAS_VAL_F32;
    out_res->as.f32 = ctx->delta_time_seconds * ctx->time_scale;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_time_unscaled_delta(void* ud, unitas_script_host_t*, uint32_t,
                                                 const unitas_value_t*, unitas_value_t* out_res,
                                                 unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_unscaledDeltaTime context");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = UNITAS_VAL_F32;
    out_res->as.f32 = ctx->delta_time_seconds;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_time_get_scale(void* ud, unitas_script_host_t*, uint32_t,
                                            const unitas_value_t*, unitas_value_t* out_res,
                                            unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_timeScale context");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = UNITAS_VAL_F32;
    out_res->as.f32 = ctx->time_scale;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_time_set_scale(void* ud, unitas_script_host_t*, uint32_t argc,
                                            const unitas_value_t* argv, unitas_value_t*,
                                            unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || argc < 1 || argv[0].kind != UNITAS_VAL_F32) {
        write_err(out_err, "invalid Time::set_timeScale args");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    ctx->time_scale = argv[0].as.f32 >= 0.0f ? argv[0].as.f32 : 0.0f;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_time_frame_count(void* ud, unitas_script_host_t*, uint32_t,
                                              const unitas_value_t*, unitas_value_t* out_res,
                                              unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_frameCount context");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = UNITAS_VAL_I32;
    out_res->as.i32 = static_cast<int32_t>(ctx->frame_count);
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_time_now(void* ud, unitas_script_host_t*, uint32_t,
                                      const unitas_value_t*, unitas_value_t* out_res,
                                      unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !out_res) {
        write_err(out_err, "invalid Time::get_time context");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    out_res->kind = UNITAS_VAL_F32;
    out_res->as.f32 = ctx->time_seconds;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t icall_object_destroy(void* ud, unitas_script_host_t*, uint32_t argc,
                                            const unitas_value_t* argv, unitas_value_t* out_res,
                                            unitas_error_buf_t* out_err) {
    auto* ctx = static_cast<CoreIcallContext*>(ud);
    if (!ctx || !ctx->world || argc < 1 || argv[0].kind != UNITAS_VAL_U64) {
        write_err(out_err, "expected (u64 go_id)");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    ctx->world->destroy_game_object_deferred(argv[0].as.u64);
    if (out_res) {
        out_res->kind = UNITAS_VAL_VOID;
    }
    return UNITAS_SCRIPT_OK;
}

struct IcallBinding {
    const char* signature;
    unitas_icall_fn fn;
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
    {"UnityEngine.Time::get_unscaledDeltaTime", icall_time_unscaled_delta},
    {"UnityEngine.Time::get_timeScale", icall_time_get_scale},
    {"UnityEngine.Time::set_timeScale", icall_time_set_scale},
    {"UnityEngine.Time::get_time", icall_time_now},
    {"UnityEngine.Time::get_unscaledTime", icall_time_now},
    {"UnityEngine.Time::get_realtimeSinceStartup", icall_time_now},
    {"UnityEngine.Time::get_frameCount", icall_time_frame_count},
    {"UnityEngine.Object::Destroy", icall_object_destroy},
};

} // namespace

Result<void> register_core_icalls(unitas_script_host_t* host, CoreIcallContext* context) {
    if (!host || !host->vtable || !host->vtable->register_icall || !context || !context->world) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Invalid script host or CoreIcallContext");
    }
    for (const auto& binding : kCoreBindings) {
        const auto st = host->vtable->register_icall(host, binding.signature, binding.fn, context);
        if (st != UNITAS_SCRIPT_OK) {
            return Result<void>::fail(
                ErrorCode::ScriptError,
                std::string("Failed to register icall: ") + binding.signature);
        }
    }
    return Result<void>::ok();
}

} // namespace unitas
