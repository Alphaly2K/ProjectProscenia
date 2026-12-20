#include "unitas/engine/runtime.hpp"

#include <string>

namespace unitas {

Runtime::Runtime(unitas_script_host_t* script_host,
                 std::unique_ptr<RenderBackend> render_backend,
                 std::unique_ptr<AudioBackend> audio_backend)
    : host_(script_host),
      render_(std::move(render_backend)),
      audio_(std::move(audio_backend)),
      loop_(world_, icall_ctx_) {
    icall_ctx_.world = &world_;
}

Runtime::~Runtime() {
    shutdown();
}

Result<void> Runtime::initialize(const RuntimeConfig& config) {
    if (!host_ || !host_->vtable) {
        return Result<void>::fail(ErrorCode::InvalidArgument, "Script host is null");
    }
    if (host_->vtable->abi_version != UNITAS_SCRIPT_ABI_VERSION ||
        host_->vtable->struct_size < sizeof(unitas_script_host_vtable_t)) {
        return Result<void>::fail(ErrorCode::AbiMismatch,
                                  "Script host ABI version or struct_size mismatch");
    }
    if (config.forbid_jit && (host_->vtable->capabilities & UNITAS_SCRIPT_CAP_NO_JIT) == 0u) {
        return Result<void>::fail(ErrorCode::JitForbidden,
                                  "Script backend does not advertise UNITAS_SCRIPT_CAP_NO_JIT");
    }

    unitas_script_host_config_t host_cfg{};
    host_cfg.struct_size = static_cast<uint32_t>(sizeof(host_cfg));
    host_cfg.abi_version = UNITAS_SCRIPT_ABI_VERSION;
    host_cfg.forbid_jit = config.forbid_jit ? 1u : 0u;
    host_cfg.enable_debug_trace = config.enable_debug_trace ? 1u : 0u;
    host_cfg.managed_dir_utf8 = config.managed_dir.empty() ? nullptr : config.managed_dir.c_str();
    host_cfg.bcl_dir_utf8 = config.bcl_dir.empty() ? nullptr : config.bcl_dir.c_str();
    host_cfg.game_data_utf8 =
        config.game_data_dir.empty() ? nullptr : config.game_data_dir.c_str();

    char err_buf[256] = {};
    unitas_error_buf_t err{err_buf, sizeof(err_buf)};
    if (host_->vtable->init) {
        const auto st = host_->vtable->init(host_, &host_cfg, &err);
        if (st == UNITAS_SCRIPT_ERR_JIT_FORBIDDEN) {
            return Result<void>::fail(ErrorCode::JitForbidden,
                                      err_buf[0] != '\0' ? std::string(err_buf) : "JIT forbidden");
        }
        if (st != UNITAS_SCRIPT_OK) {
            return Result<void>::fail(
                ErrorCode::ScriptError,
                err_buf[0] != '\0' ? std::string(err_buf) : "Script host init failed");
        }
    }

    if (auto r = register_core_icalls(host_, &icall_ctx_); !r) {
        return r;
    }

    if (render_) {
        if (auto r = render_->initialize(config.width, config.height); !r) {
            return r;
        }
    }
    if (audio_) {
        if (auto r = audio_->initialize(); !r) {
            return r;
        }
    }

    loop_.set_script_host(host_);
    initialized_ = true;
    return Result<void>::ok();
}

Result<void> Runtime::step_frame(float delta_seconds) {
    if (!initialized_) {
        return Result<void>::fail(ErrorCode::InvalidArgument, "Runtime not initialized");
    }
    if (audio_) {
        audio_->update(delta_seconds);
    }
    if (auto r = loop_.step_frame(delta_seconds); !r) {
        return r;
    }
    if (render_) {
        render_->begin_frame(FrameClearParams{});
        render_->end_frame();
    }
    return Result<void>::ok();
}

void Runtime::shutdown() {
    if (!initialized_) {
        return;
    }
    for (InstanceId id : world_.behaviour_ids()) {
        if (auto* slot = world_.find_behaviour(id)) {
            if (slot->vm_handle != UNITAS_VM_HANDLE_NULL && host_ && host_->vtable &&
                host_->vtable->release_handle) {
                host_->vtable->release_handle(host_, slot->vm_handle);
                slot->vm_handle = UNITAS_VM_HANDLE_NULL;
            }
        }
    }
    if (audio_) {
        audio_->shutdown();
    }
    if (render_) {
        render_->shutdown();
    }
    if (host_ && host_->vtable && host_->vtable->shutdown) {
        host_->vtable->shutdown(host_);
    }
    initialized_ = false;
}

} // namespace unitas
