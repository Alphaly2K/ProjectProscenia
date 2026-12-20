#pragma once

#include "unitas/render/render_backend.hpp"

#include <memory>

namespace unitas {

// Offscreen-capable Metal 2D rendering backend (macOS / iOS).
// Compiles cleanly behind PIMPL so no Objective-C / Metal headers leak to callers.
class MetalRenderBackend final : public RenderBackend {
public:
    MetalRenderBackend();
    ~MetalRenderBackend() override;

    MetalRenderBackend(const MetalRenderBackend&) = delete;
    MetalRenderBackend& operator=(const MetalRenderBackend&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override { return "metal"; }
    [[nodiscard]] Result<void> initialize(uint32_t width, uint32_t height) override;
    void resize(uint32_t width, uint32_t height) override;

    [[nodiscard]] Result<TextureHandle> create_texture_rgba8(
        uint32_t width, uint32_t height, std::span<const uint8_t> rgba_pixels) override;
    void destroy_texture(TextureHandle handle) override;

    void begin_frame(const FrameClearParams& clear) override;
    void draw_quad(const QuadDrawCmd& cmd) override;
    void end_frame() override;
    [[nodiscard]] Result<std::vector<uint8_t>> readback_rgba8() override;
    void shutdown() override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace unitas
