#pragma once

#include "unitas/audio/audio_backend.hpp"
#include "unitas/core/result.hpp"
#include "unitas/engine/icall_registry.hpp"
#include "unitas/engine/player_loop.hpp"
#include "unitas/engine/scene_world.hpp"
#include "unitas/render/render_backend.hpp"
#include "unitas/script_abi/unitas_script_host.h"

#include <cstdint>
#include <memory>
#include <string>

namespace unitas {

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
    Runtime(unitas_script_host_t* script_host,
            std::unique_ptr<RenderBackend> render_backend = std::make_unique<NullRenderBackend>(),
            std::unique_ptr<AudioBackend> audio_backend = std::make_unique<NullAudioBackend>());
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    [[nodiscard]] Result<void> initialize(const RuntimeConfig& config);
    [[nodiscard]] Result<void> step_frame(float delta_seconds);
    void shutdown();

    [[nodiscard]] SceneWorld& world() noexcept { return world_; }
    [[nodiscard]] const SceneWorld& world() const noexcept { return world_; }
    [[nodiscard]] unitas_script_host_t* script_host() const noexcept { return host_; }
    [[nodiscard]] RenderBackend& render_backend() noexcept { return *render_; }
    [[nodiscard]] AudioBackend& audio_backend() noexcept { return *audio_; }
    [[nodiscard]] const CoreIcallContext& time_context() const noexcept { return icall_ctx_; }

private:
    unitas_script_host_t* host_ = nullptr; // Borrowed; caller owns lifetime via vtable->destroy.
    std::unique_ptr<RenderBackend> render_;
    std::unique_ptr<AudioBackend> audio_;
    SceneWorld world_;
    CoreIcallContext icall_ctx_;
    PlayerLoop loop_;
    bool initialized_ = false;
};

} // namespace unitas
