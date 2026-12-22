#pragma once

#include "proscenia/assets/boot_manifests.hpp"
#include "proscenia/audio/audio_backend.hpp"
#include "proscenia/core/result.hpp"
#include "proscenia/engine/icall_registry.hpp"
#include "proscenia/engine/player_loop.hpp"
#include "proscenia/engine/scene_world.hpp"
#include "proscenia/render/render_backend.hpp"
#include "proscenia/script_abi/proscenia_script_host.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace proscenia {

struct RuntimeConfig {
    uint32_t width = 1280;
    uint32_t height = 720;
    bool forbid_jit = true; // Hard default for iOS no-JIT compliance.
    bool enable_debug_trace = false;
    std::string game_data_dir;
    std::string managed_dir;
    std::string bcl_dir;
};

// Top-level runtime orchestrating SceneWorld + swappable ScriptHost + RenderBackend + AudioBackend.
class Runtime {
public:
    Runtime(proscenia_script_host_t* script_host,
            std::unique_ptr<RenderBackend> render_backend = std::make_unique<NullRenderBackend>(),
            std::unique_ptr<AudioBackend> audio_backend = std::make_unique<NullAudioBackend>());
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    [[nodiscard]] Result<void> initialize(const RuntimeConfig& config);
    [[nodiscard]] Result<void> step_frame(float delta_seconds);
    void shutdown();

    // Invokes static 0-arg methods listed for the specified RuntimeInitLoadType phase
    // strictly through the C11 script host ABI. Returns number of methods invoked.
    [[nodiscard]] Result<size_t> dispatch_runtime_init_phase(
        const std::vector<RuntimeInitEntry>& entries, RuntimeInitLoadType phase,
        bool continue_on_error = false);

    // Pre-registers an already-loaded assembly handle for lookup during runtime init dispatch.
    void register_loaded_assembly(const std::string& assembly_name, proscenia_vm_assembly_t handle);

    [[nodiscard]] SceneWorld& world() noexcept { return world_; }
    [[nodiscard]] const SceneWorld& world() const noexcept { return world_; }
    [[nodiscard]] proscenia_script_host_t* script_host() const noexcept { return host_; }
    [[nodiscard]] RenderBackend& render_backend() noexcept { return *render_; }
    [[nodiscard]] AudioBackend& audio_backend() noexcept { return *audio_; }
    [[nodiscard]] const CoreIcallContext& time_context() const noexcept { return icall_ctx_; }

private:
    proscenia_script_host_t* host_ = nullptr; // Borrowed; caller owns lifetime via vtable->destroy.
    std::unique_ptr<RenderBackend> render_;
    std::unique_ptr<AudioBackend> audio_;
    SceneWorld world_;
    CoreIcallContext icall_ctx_;
    PlayerLoop loop_;
    std::string managed_dir_;
    std::unordered_map<std::string, proscenia_vm_assembly_t> loaded_assemblies_;
    bool initialized_ = false;
};

} // namespace proscenia
