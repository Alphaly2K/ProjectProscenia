#pragma once

#include "proscenia/render/render_backend.hpp"

#include <memory>

namespace proscenia {

// Offscreen-capable EGL + OpenGL ES 3.0 2D rendering backend (Android).
// Uses PIMPL so no EGL / GLES / NDK headers leak to callers or engine core.
class EglGlesRenderBackend final : public RenderBackend {
public:
    EglGlesRenderBackend();
    ~EglGlesRenderBackend() override;

    EglGlesRenderBackend(const EglGlesRenderBackend&) = delete;
    EglGlesRenderBackend& operator=(const EglGlesRenderBackend&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override { return "gles3"; }
    [[nodiscard]] Result<void> initialize(uint32_t width, uint32_t height) override;
    void resize(uint32_t width, uint32_t height) override;

    [[nodiscard]] Result<TextureHandle> create_texture_rgba8(
        uint32_t width, uint32_t height, std::span<const uint8_t> rgba_pixels) override;
    [[nodiscard]] bool update_texture_rgba8(TextureHandle handle, uint32_t width, uint32_t height,
                                            std::span<const uint8_t> rgba_pixels) override;
    [[nodiscard]] Result<TextureHandle> create_render_target(
        uint32_t width, uint32_t height, bool single_channel = false) override;
    void destroy_texture(TextureHandle handle) override;

    void begin_frame(const FrameClearParams& clear) override;
    [[nodiscard]] bool begin_offscreen_frame(uint32_t width, uint32_t height,
                                             const Color& clear) override;
    [[nodiscard]] bool end_offscreen_frame_readback(std::vector<uint8_t>& out_rgba) override;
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

    // Attaches an ANativeWindow* (borrowed; caller retains ownership or releases after detaching).
    // Pass nullptr to detach and return to offscreen EGL pbuffer rendering.
    [[nodiscard]] Result<void> attach_native_window(void* a_native_window);
    [[nodiscard]] uint64_t presented_frames() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace proscenia
