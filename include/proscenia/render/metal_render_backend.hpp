#pragma once

#include "proscenia/render/render_backend.hpp"

#include <memory>

namespace proscenia {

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
    [[nodiscard]] Result<TextureHandle> create_render_target(
        uint32_t width, uint32_t height, bool single_channel = false) override;
    void destroy_texture(TextureHandle handle) override;

    void begin_frame(const FrameClearParams& clear) override;
    [[nodiscard]] bool begin_render_target(
        TextureHandle target, bool clear_color = true,
        const Color& clear = {0.0f, 0.0f, 0.0f, 0.0f}) override;
    void end_render_target() override;
    void draw_quad(const QuadDrawCmd& cmd) override;
    void draw_indexed_triangles(TextureHandle texture, std::span<const Vertex2D> vertices,
                                std::span<const uint32_t> indices,
                                BlendMode blend = BlendMode::Alpha) override;
    void draw_indexed_triangles_ex(TextureHandle texture, std::span<const Vertex2D> vertices,
                                   std::span<const uint32_t> indices,
                                   const Draw2DOptions& opts) override;
    void set_scissor_rect(const Rect* rect) override;
    void end_frame() override;
    [[nodiscard]] Result<std::vector<uint8_t>> readback_rgba8() override;
    void shutdown() override;

    // Requests that the next begin_frame()..end_frame() renders through the shared offscreen
    // RGBA8 target so readback_rgba8() returns exact frame pixels even with a native layer.
    void request_frame_capture();

    // Optional native presentation surface (expects a CAMetalLayer* passed via __bridge void*).
    // Pass nullptr to return to offscreen RGBA8 rendering for readback/tests.
    [[nodiscard]] Result<void> attach_native_layer(void* ca_metal_layer);
    [[nodiscard]] uint64_t presented_drawables() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace proscenia
