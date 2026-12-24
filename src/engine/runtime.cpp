#include "proscenia/engine/runtime.hpp"

#include "proscenia/core/log.hpp"

#include <string>

namespace proscenia {

Runtime::Runtime(proscenia_script_host_t* script_host,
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
    if (host_->vtable->abi_version != PROSCENIA_SCRIPT_ABI_VERSION ||
        host_->vtable->struct_size < sizeof(proscenia_script_host_vtable_t)) {
        return Result<void>::fail(ErrorCode::AbiMismatch,
                                  "Script host ABI version or struct_size mismatch");
    }
    if (config.forbid_jit && (host_->vtable->capabilities & PROSCENIA_SCRIPT_CAP_NO_JIT) == 0u) {
        return Result<void>::fail(ErrorCode::JitForbidden,
                                  "Script backend does not advertise PROSCENIA_SCRIPT_CAP_NO_JIT");
    }

    proscenia_script_host_config_t host_cfg{};
    host_cfg.struct_size = static_cast<uint32_t>(sizeof(host_cfg));
    host_cfg.abi_version = PROSCENIA_SCRIPT_ABI_VERSION;
    host_cfg.forbid_jit = config.forbid_jit ? 1u : 0u;
    host_cfg.enable_debug_trace = config.enable_debug_trace ? 1u : 0u;
    host_cfg.managed_dir_utf8 = config.managed_dir.empty() ? nullptr : config.managed_dir.c_str();
    host_cfg.bcl_dir_utf8 = config.bcl_dir.empty() ? nullptr : config.bcl_dir.c_str();
    host_cfg.game_data_utf8 =
        config.game_data_dir.empty() ? nullptr : config.game_data_dir.c_str();

    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    if (host_->vtable->init) {
        const auto st = host_->vtable->init(host_, &host_cfg, &err);
        if (st == PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN) {
            return Result<void>::fail(ErrorCode::JitForbidden,
                                      err_buf[0] != '\0' ? std::string(err_buf) : "JIT forbidden");
        }
        if (st != PROSCENIA_SCRIPT_OK) {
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
    managed_dir_ = config.managed_dir;
    initialized_ = true;
    return Result<void>::ok();
}

void Runtime::register_loaded_assembly(const std::string& assembly_name,
                                       proscenia_vm_assembly_t handle) {
    if (handle != PROSCENIA_VM_HANDLE_NULL) {
        loaded_assemblies_[assembly_name] = handle;
    }
}

Result<size_t> Runtime::dispatch_runtime_init_phase(const std::vector<RuntimeInitEntry>& entries,
                                                    RuntimeInitLoadType phase,
                                                    bool continue_on_error) {
    if (!initialized_ || !host_ || !host_->vtable) {
        return Result<size_t>::fail(ErrorCode::InvalidArgument, "Runtime not initialized");
    }
    const int32_t want = static_cast<int32_t>(phase);
    size_t invoked = 0;

    for (const auto& entry : entries) {
        if (entry.load_type != want) continue;

        proscenia_vm_assembly_t asm_h = PROSCENIA_VM_HANDLE_NULL;
        if (auto it = loaded_assemblies_.find(entry.assembly_name);
            it != loaded_assemblies_.end()) {
            asm_h = it->second;
        } else if (!managed_dir_.empty() && host_->vtable->load_assembly_file) {
            const std::string dll_path = managed_dir_ + "/" + entry.assembly_name + ".dll";
            char err_buf[1024] = {};
            proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
            if (host_->vtable->load_assembly_file(host_, dll_path.c_str(), &asm_h, &err) ==
                PROSCENIA_SCRIPT_OK) {
                loaded_assemblies_.emplace(entry.assembly_name, asm_h);
            }
        }
        if (asm_h == PROSCENIA_VM_HANDLE_NULL) {
            log_message(LogLevel::Warning,
                        "RuntimeInit skipped (assembly unavailable): " + entry.assembly_name);
            continue;
        }

        proscenia_vm_class_t klass = PROSCENIA_VM_HANDLE_NULL;
        if (host_->vtable->find_class(host_, asm_h, entry.namespace_name.c_str(),
                                      entry.class_name.c_str(), &klass) != PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        "RuntimeInit skipped (class not found): " + entry.class_name);
            continue;
        }

        proscenia_vm_method_t method = PROSCENIA_VM_HANDLE_NULL;
        if (host_->vtable->find_method(host_, klass, entry.method_name.c_str(), 0u, &method) !=
            PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        "RuntimeInit skipped (method not found): " + entry.method_name);
            continue;
        }

        char err_buf[1024] = {};
        proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
        proscenia_value_t res{};
        const auto st =
            host_->vtable->invoke_method(host_, method, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr, &res,
                                         &err);
        if (st != PROSCENIA_SCRIPT_OK) {
            const std::string msg =
                err_buf[0] != '\0' ? std::string(err_buf)
                                   : ("RuntimeInit invoke failed: " + entry.class_name +
                                      "::" + entry.method_name);
            if (continue_on_error) {
                log_message(LogLevel::Warning,
                            "RuntimeInit skipped (" + entry.assembly_name + " " +
                                entry.class_name + "::" + entry.method_name + "): " + msg);
                continue;
            }
            return Result<size_t>::fail(ErrorCode::ScriptError, msg);
        }
        ++invoked;
    }

    return Result<size_t>::ok(invoked);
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
            if (slot->vm_handle != PROSCENIA_VM_HANDLE_NULL && host_ && host_->vtable &&
                host_->vtable->release_handle) {
                host_->vtable->release_handle(host_, slot->vm_handle);
                slot->vm_handle = PROSCENIA_VM_HANDLE_NULL;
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
    loaded_assemblies_.clear();
    initialized_ = false;
}

} // namespace proscenia
