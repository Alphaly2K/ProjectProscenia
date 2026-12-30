#pragma once

#include "proscenia/core/math.hpp"
#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace proscenia {

using TextureHandle = uint64_t;
constexpr TextureHandle kNullTextureHandle = 0;

struct FrameClearParams {
    Color color{0.08f, 0.08f, 0.12f, 1.0f};
    bool clear_color = true;
    bool clear_depth = true;
};

struct QuadDrawCmd {
    TextureHandle texture = kNullTextureHandle;
    Rect rect{0.0f, 0.0f, 1.0f, 1.0f}; // In pixels (origin top-left for 2D/UI).
    Rect uv{0.0f, 0.0f, 1.0f, 1.0f};
    Color tint{1.0f, 1.0f, 1.0f, 1.0f};
    float rotation_rad = 0.0f; // Clockwise rotation in radians around quad center.
};

enum class BlendMode : uint8_t {
    Alpha = 0,
    Additive = 1,
    Multiply = 2,
    Screen = 3,
};

enum class CompressedTextureFormat : uint8_t {
    BC1_RGBA = 1, // DXT1 / BC1 (8 bytes per 4x4 block)
    BC3_RGBA = 2, // DXT5 / BC3 (16 bytes per 4x4 block)
    BC7_RGBA = 3, // BC7 (16 bytes per 4x4 block)
};

struct Draw2DOptions {
    BlendMode blend = BlendMode::Alpha;
    Color multiply_color{1.0f, 1.0f, 1.0f, 1.0f};
    Color screen_color{0.0f, 0.0f, 0.0f, 0.0f};
    bool premultiplied_texture = false;
    TextureHandle mask_texture = kNullTextureHandle;
    bool invert_mask = false;
    bool repeat_texture = false; // Uses REPEAT sampler wrap mode for tiled 3D/UI textures
    float blur_radius_px = 0.0f; // > 0 enables GPU Gaussian blur (pixels in source texture space)
    uint8_t blur_axis = 0u;      // 0 = horizontal 1D, 1 = vertical 1D, 2 = isotropic 2D
};

struct Vertex2D {
    float x = 0.0f;
    float y = 0.0f;
    float u = 0.0f;
    float v = 0.0f;
    Color color{1.0f, 1.0f, 1.0f, 1.0f};
};

// Abstract rendering boundary (implementations: NullRenderBackend, MetalRenderBackend;
// future: VulkanRenderBackend). Zero platform GPU headers allowed in engine core.
class RenderBackend {
public:
    virtual ~RenderBackend() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual Result<void> initialize(uint32_t width, uint32_t height) = 0;
    virtual void resize(uint32_t width, uint32_t height) = 0;

    [[nodiscard]] virtual Result<TextureHandle> create_texture_rgba8(
        uint32_t width, uint32_t height, std::span<const uint8_t> rgba_pixels) = 0;
    // Optional in-place RGBA8 upload for dynamic/streaming textures (e.g. VideoPlayer).
    // Returns false if unsupported or dimensions do not match (caller falls back to recreate).
    [[nodiscard]] virtual bool update_texture_rgba8(TextureHandle handle, uint32_t width,
                                                    uint32_t height,
                                                    std::span<const uint8_t> rgba_pixels) {
        (void)handle;
        (void)width;
        (void)height;
        (void)rgba_pixels;
        return false;
    }
    [[nodiscard]] virtual bool supports_compressed_texture(
        CompressedTextureFormat format) const noexcept {
        (void)format;
        return false;
    }
    // Uploads pre-compressed block data (mip 0, tightly packed). When origin_bottom_left is true
    // (Unity Texture2D convention), the backend flips V (v -> 1 - v) on sampling so callers keep
    // uniform top-down UVs without re-encoding compressed blocks on CPU.
    [[nodiscard]] virtual Result<TextureHandle> create_texture_compressed(
        uint32_t width, uint32_t height, CompressedTextureFormat format,
        std::span<const uint8_t> block_data, bool origin_bottom_left = false) {
        (void)width;
        (void)height;
        (void)format;
        (void)block_data;
        (void)origin_bottom_left;
        return Result<TextureHandle>::fail(ErrorCode::Unsupported,
                                           "create_texture_compressed not supported by backend");
    }
    // Optional streaming compressed texture upload so large BCn textures (32-128 MB) can be read
    // and uploaded in bounded row strips without allocating full-texture CPU/staging buffers.
    [[nodiscard]] virtual bool supports_streaming_compressed_upload() const noexcept {
        return false;
    }
    [[nodiscard]] virtual Result<TextureHandle> create_texture_compressed_empty(
        uint32_t width, uint32_t height, CompressedTextureFormat format,
        bool origin_bottom_left = false) {
        (void)width;
        (void)height;
        (void)format;
        (void)origin_bottom_left;
        return Result<TextureHandle>::fail(
            ErrorCode::Unsupported, "create_texture_compressed_empty not supported by backend");
    }
    [[nodiscard]] virtual bool upload_texture_compressed_rows(
        TextureHandle handle, uint32_t y_offset, uint32_t height_rows,
        std::span<const uint8_t> block_data) {
        (void)handle;
        (void)y_offset;
        (void)height_rows;
        (void)block_data;
        return false;
    }
    // Optional offscreen render target usable as a texture handle (single_channel=true for masks).
    [[nodiscard]] virtual Result<TextureHandle> create_render_target(
        uint32_t width, uint32_t height, bool single_channel = false) {
        (void)width;
        (void)height;
        (void)single_channel;
        return Result<TextureHandle>::fail(ErrorCode::Unsupported,
                                           "create_render_target not supported by backend");
    }
    virtual void destroy_texture(TextureHandle handle) = 0;

    virtual void begin_frame(const FrameClearParams& clear) = 0;
    // Optional offscreen pass redirection within the active frame (restored via end_render_target).
    [[nodiscard]] virtual bool begin_render_target(TextureHandle target,
                                                   bool clear_color = true,
                                                   const Color& clear = {0.0f, 0.0f, 0.0f, 0.0f}) {
        (void)target;
        (void)clear_color;
        (void)clear;
        return false;
    }
    virtual void end_render_target() {}
    virtual void draw_quad(const QuadDrawCmd& cmd) = 0;
    // Optional indexed 2D triangle list submission in pixel space (origin top-left).
    virtual void draw_indexed_triangles(TextureHandle texture, std::span<const Vertex2D> vertices,
                                        std::span<const uint32_t> indices,
                                        BlendMode blend = BlendMode::Alpha) {
        (void)texture;
        (void)vertices;
        (void)indices;
        (void)blend;
    }
    // Extended indexed 2D triangle submission with multiply/screen color and optional mask texture.
    virtual void draw_indexed_triangles_ex(TextureHandle texture,
                                           std::span<const Vertex2D> vertices,
                                           std::span<const uint32_t> indices,
                                           const Draw2DOptions& opts) {
        draw_indexed_triangles(texture, vertices, indices, opts.blend);
    }
    // Optional clip rectangle in pixels (origin top-left); nullptr resets to full framebuffer.
    virtual void set_scissor_rect(const Rect* rect) { (void)rect; }
    virtual void end_frame() = 0;

    // Optional offscreen RGBA8 readback for headless GPU tests and diagnostics.
    [[nodiscard]] virtual Result<std::vector<uint8_t>> readback_rgba8() {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::Unsupported,
                                                  "readback_rgba8 not supported by backend");
    }

    // Optional isolated offscreen RGBA8 pass (e.g. Camera.Render() -> RenderTexture) that does
    // not touch the swapchain or main framebuffer. Call only outside begin_frame()/end_frame().
    [[nodiscard]] virtual bool begin_offscreen_frame(uint32_t width, uint32_t height,
                                                     const Color& clear) {
        (void)width;
        (void)height;
        (void)clear;
        return false;
    }
    [[nodiscard]] virtual bool end_offscreen_frame_readback(std::vector<uint8_t>& out_rgba) {
        (void)out_rgba;
        return false;
    }
    // Optional isolated GPU-only offscreen pass targeting an existing RenderTarget texture
    // (zero CPU readback, no swapchain touch). Call only outside begin_frame()/end_frame().
    [[nodiscard]] virtual bool begin_offscreen_render_target(TextureHandle target,
                                                             const Color& clear) {
        (void)target;
        (void)clear;
        return false;
    }
    [[nodiscard]] virtual bool end_offscreen_render_target() { return false; }

    virtual void shutdown() = 0;
};

class NullRenderBackend final : public RenderBackend {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return "null"; }
    [[nodiscard]] Result<void> initialize(uint32_t width, uint32_t height) override {
        width_ = width;
        height_ = height;
        return Result<void>::ok();
    }
    void resize(uint32_t width, uint32_t height) override {
        width_ = width;
        height_ = height;
    }
    [[nodiscard]] Result<TextureHandle> create_texture_rgba8(
        uint32_t, uint32_t, std::span<const uint8_t>) override {
        return Result<TextureHandle>::ok(next_tex_++);
    }
    void destroy_texture(TextureHandle) override {}
    void begin_frame(const FrameClearParams&) override {}
    void draw_quad(const QuadDrawCmd&) override { ++quads_drawn_; }
    void end_frame() override { ++frames_presented_; }
    void shutdown() override {}

    [[nodiscard]] uint64_t frames_presented() const noexcept { return frames_presented_; }
    [[nodiscard]] uint64_t quads_drawn() const noexcept { return quads_drawn_; }
    [[nodiscard]] uint32_t width() const noexcept { return width_; }
    [[nodiscard]] uint32_t height() const noexcept { return height_; }

private:
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    TextureHandle next_tex_ = 1;
    uint64_t quads_drawn_ = 0;
    uint64_t frames_presented_ = 0;
};

} // namespace proscenia
