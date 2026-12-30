#pragma once

#include "proscenia/render/render_backend.hpp"

#include <memory>

namespace proscenia {

// Cross-platform SDL3 GPU rendering backend (Metal via MSL on Apple; extensible to Vulkan SPIR-V /
// D3D12 DXIL). Compiles cleanly behind PIMPL so no SDL headers leak to engine callers.
class SdlGpuRenderBackend final : public RenderBackend {
public:
    SdlGpuRenderBackend();
    ~SdlGpuRenderBackend() override;

    SdlGpuRenderBackend(const SdlGpuRenderBackend&) = delete;
    SdlGpuRenderBackend& operator=(const SdlGpuRenderBackend&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override { return "sdl_gpu"; }
    [[nodiscard]] Result<void> initialize(uint32_t width, uint32_t height) override;
    void resize(uint32_t width, uint32_t height) override;

    [[nodiscard]] Result<TextureHandle> create_texture_rgba8(
        uint32_t width, uint32_t height, std::span<const uint8_t> rgba_pixels) override;
    [[nodiscard]] bool update_texture_rgba8(TextureHandle handle, uint32_t width, uint32_t height,
                                            std::span<const uint8_t> rgba_pixels) override;
    [[nodiscard]] bool supports_compressed_texture(
        CompressedTextureFormat format) const noexcept override;
    [[nodiscard]] Result<TextureHandle> create_texture_compressed(
        uint32_t width, uint32_t height, CompressedTextureFormat format,
        std::span<const uint8_t> block_data, bool origin_bottom_left = false) override;
    [[nodiscard]] bool supports_streaming_compressed_upload() const noexcept override;
    [[nodiscard]] Result<TextureHandle> create_texture_compressed_empty(
        uint32_t width, uint32_t height, CompressedTextureFormat format,
        bool origin_bottom_left = false) override;
    [[nodiscard]] bool upload_texture_compressed_rows(
        TextureHandle handle, uint32_t y_offset, uint32_t height_rows,
        std::span<const uint8_t> block_data) override;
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
    [[nodiscard]] bool begin_offscreen_frame(uint32_t width, uint32_t height,
                                             const Color& clear) override;
    [[nodiscard]] bool end_offscreen_frame_readback(std::vector<uint8_t>& out_rgba) override;
    [[nodiscard]] bool begin_offscreen_render_target(TextureHandle target,
                                                     const Color& clear) override;
    [[nodiscard]] bool end_offscreen_render_target() override;
    void shutdown() override;

    // Requests that the next begin_frame()..end_frame() renders through the RGBA8 offscreen target
    // and downloads exact RGBA8 pixels so readback_rgba8() works even while presenting to a window.
    void request_frame_capture();
    // Downloads the most recently completed offscreen RGBA8 frame on demand (headless mode or
    // after a requested capture). Zero overhead on frames that never call it.
    [[nodiscard]] bool capture_last_frame_rgba8(uint32_t& out_w, uint32_t& out_h,
                                                std::vector<uint8_t>& out_rgba);

    // Optional native SDL3 presentation window (expects an SDL_Window* cast to void*).
    // Pass nullptr to return to headless offscreen RGBA8 rendering.
    [[nodiscard]] Result<void> attach_window(void* sdl_window);
    [[nodiscard]] uint64_t presented_frames() const noexcept;
    void dump_memory_stats() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace proscenia
