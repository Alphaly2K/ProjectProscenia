#include "proscenia/render/sdl_gpu_render_backend.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

namespace proscenia {

namespace {

// SDL_gpu MSL resource binding rules:
// - Uniform buffers start at [[buffer(0)]] per stage.
// - Vertex buffers bind starting at [[buffer(14)]] (handled automatically by [[stage_in]]).
// - Sampled textures and matching samplers pair at [[texture(n)]] / [[sampler(n)]].
static const char* kQuadShaderMsl = R"(
#include <metal_stdlib>
using namespace metal;

struct VertexIn {
    float2 pos [[attribute(0)]];
    float2 uv  [[attribute(1)]];
    float4 col [[attribute(2)]];
};

struct VertexOut {
    float4 position [[position]];
    float2 uv;
    float4 col;
};

struct VsUniforms {
    float4 viewport; // xy = logical/target pixel viewport
};

vertex VertexOut vs_quad(VertexIn in [[stage_in]],
                         constant VsUniforms& vu [[buffer(0)]]) {
    VertexOut out;
    float2 vp = max(vu.viewport.xy, float2(1.0));
    float2 ndc;
    ndc.x = (in.pos.x / vp.x) * 2.0 - 1.0;
    ndc.y = 1.0 - (in.pos.y / vp.y) * 2.0;
    out.position = float4(ndc, 0.0, 1.0);
    out.uv = in.uv;
    out.col = in.col;
    return out;
}

fragment float4 fs_quad(VertexOut in [[stage_in]],
                        texture2d<float> tex [[texture(0)]],
                        sampler samp [[sampler(0)]]) {
    return tex.sample(samp, in.uv) * in.col;
}

struct DrawUniforms {
    float4 multiply_color;
    float4 screen_color;
    float2 viewport;
    int flags; // bit0=has_mask, bit1=invert_mask, bit2=premultiplied_tex, bit3=blur_1d, bit4=blur_2d
    int pad;
    float4 blur_params; // xy = step in UV space, z = radius_px
};

fragment float4 fs_quad_ex(VertexOut in [[stage_in]],
                           texture2d<float> tex [[texture(0)]],
                           texture2d<float> mask_tex [[texture(1)]],
                           sampler samp [[sampler(0)]],
                           sampler mask_samp [[sampler(1)]],
                           constant DrawUniforms& u [[buffer(0)]]) {
    float4 c;
    if ((u.flags & 8) != 0) {
        // 13-tap separable Gaussian kernel (sigma ~= 2.4 taps; step = radius / 6 in UV space).
        constexpr float w[7] = {
            0.16670f, 0.15284f, 0.11777f, 0.07625f, 0.04148f, 0.01896f, 0.00728f
        };
        float2 step_uv = u.blur_params.xy;
        float2 lo = float2(0.0005f);
        float2 hi = float2(0.9995f);
        float4 acc = tex.sample(samp, clamp(in.uv, lo, hi)) * w[0];
        float wsum = w[0];
        for (int i = 1; i <= 6; ++i) {
            float2 off = step_uv * float(i);
            acc += tex.sample(samp, clamp(in.uv + off, lo, hi)) * w[i];
            acc += tex.sample(samp, clamp(in.uv - off, lo, hi)) * w[i];
            wsum += 2.0f * w[i];
        }
        c = acc / wsum;
    } else if ((u.flags & 16) != 0) {
        // 9-tap isotropic 2D Gaussian kernel (single-pass blur fallback).
        float2 s = u.blur_params.xy;
        float2 lo = float2(0.0005f);
        float2 hi = float2(0.9995f);
        float4 acc = tex.sample(samp, clamp(in.uv, lo, hi)) * 0.25f;
        acc += tex.sample(samp, clamp(in.uv + float2( s.x, 0.0f), lo, hi)) * 0.125f;
        acc += tex.sample(samp, clamp(in.uv + float2(-s.x, 0.0f), lo, hi)) * 0.125f;
        acc += tex.sample(samp, clamp(in.uv + float2(0.0f,  s.y), lo, hi)) * 0.125f;
        acc += tex.sample(samp, clamp(in.uv + float2(0.0f, -s.y), lo, hi)) * 0.125f;
        acc += tex.sample(samp, clamp(in.uv + float2( s.x,  s.y), lo, hi)) * 0.0625f;
        acc += tex.sample(samp, clamp(in.uv + float2(-s.x,  s.y), lo, hi)) * 0.0625f;
        acc += tex.sample(samp, clamp(in.uv + float2( s.x, -s.y), lo, hi)) * 0.0625f;
        acc += tex.sample(samp, clamp(in.uv + float2(-s.x, -s.y), lo, hi)) * 0.0625f;
        c = acc;
    } else {
        c = tex.sample(samp, in.uv);
    }
    float tex_a = clamp(c.a, 0.0, 1.0);
    float3 rgb = c.rgb;
    float a = tex_a * in.col.a;
    bool is_premul = (u.flags & 4) != 0;
    if (is_premul) {
        rgb = rgb * u.multiply_color.rgb;
        rgb = rgb + u.screen_color.rgb * tex_a - rgb * u.screen_color.rgb;
        rgb *= in.col.rgb * in.col.a;
    } else {
        rgb = rgb * u.multiply_color.rgb;
        rgb = (rgb + u.screen_color.rgb) - (rgb * u.screen_color.rgb);
        rgb *= in.col.rgb;
    }
    if ((u.flags & 1) != 0) {
        float2 suv = in.position.xy / max(u.viewport, float2(1.0));
        float m = clamp(mask_tex.sample(mask_samp, suv).r, 0.0, 1.0);
        if ((u.flags & 2) != 0) m = 1.0 - m;
        a *= m;
        if (is_premul) rgb *= m;
    }
    return is_premul ? float4(rgb, a) : float4(rgb * a, a);
}

fragment float4 fs_mask_write(VertexOut in [[stage_in]],
                              texture2d<float> tex [[texture(0)]],
                              texture2d<float> mask_tex [[texture(1)]],
                              sampler samp [[sampler(0)]],
                              sampler mask_samp [[sampler(1)]],
                              constant DrawUniforms& u [[buffer(0)]]) {
    float a = clamp(tex.sample(samp, in.uv).a * in.col.a, 0.0, 1.0);
    if ((u.flags & 1) != 0) {
        float2 suv = in.position.xy / max(u.viewport, float2(1.0));
        float m = clamp(mask_tex.sample(mask_samp, suv).r, 0.0, 1.0);
        if ((u.flags & 2) != 0) m = 1.0 - m;
        a *= m;
    }
    return float4(a, a, a, a);
}
)";

struct VsUniformsCpu {
    float viewport[4]{1.0f, 1.0f, 0.0f, 0.0f};
};

struct DrawUniformsCpu {
    float mc[4]{1.0f, 1.0f, 1.0f, 1.0f};
    float sc[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float vp[2]{1.0f, 1.0f};
    int32_t flags = 0;
    int32_t pad = 0;
    float blur[4]{0.0f, 0.0f, 0.0f, 0.0f};
};

static_assert(sizeof(Vertex2D) == 32u, "Vertex2D expected tightly packed 32-byte layout");

SDL_GPUColorTargetBlendState make_straight_blend(BlendMode mode) noexcept {
    SDL_GPUColorTargetBlendState b{};
    b.enable_blend = true;
    b.color_blend_op = SDL_GPU_BLENDOP_ADD;
    b.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    if (mode == BlendMode::Alpha) {
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    } else if (mode == BlendMode::Additive) {
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    } else if (mode == BlendMode::Multiply) {
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_DST_COLOR;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    } else {
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_SRC_ALPHA;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    }
    return b;
}

SDL_GPUColorTargetBlendState make_premul_blend(BlendMode mode) noexcept {
    SDL_GPUColorTargetBlendState b{};
    b.enable_blend = true;
    b.color_blend_op = SDL_GPU_BLENDOP_ADD;
    b.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    if (mode == BlendMode::Alpha) {
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    } else if (mode == BlendMode::Additive) {
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    } else if (mode == BlendMode::Multiply) {
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_DST_COLOR;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    } else {
        b.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        b.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ZERO;
        b.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
        b.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
    }
    return b;
}

SDL_GPUTextureFormat to_sdl_compressed_format(CompressedTextureFormat fmt) noexcept {
    switch (fmt) {
        case CompressedTextureFormat::BC1_RGBA:
            return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM;
        case CompressedTextureFormat::BC3_RGBA:
            return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
        case CompressedTextureFormat::BC7_RGBA:
            return SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM;
    }
    return SDL_GPU_TEXTUREFORMAT_INVALID;
}

} // namespace

struct SdlGpuRenderBackend::Impl {
    struct TexEntry {
        SDL_GPUTexture* tex = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        SDL_GPUTextureFormat format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        bool is_rt = false;
        bool origin_bottom_left = false;
    };

    enum class DrawKind : uint8_t {
        Straight = 0,
        Ex = 1,
        MaskR8 = 2,
    };

    struct RecordedDraw {
        DrawKind kind = DrawKind::Straight;
        BlendMode blend = BlendMode::Alpha;
        SDL_GPUTexture* tex = nullptr;
        SDL_GPUTexture* mask_tex = nullptr;
        uint32_t first_index = 0;
        uint32_t index_count = 0;
        int32_t vertex_offset = 0;
        DrawUniformsCpu uniforms{};
        bool has_scissor = false;
        SDL_Rect scissor{};
        bool repeat_texture = false;
    };

    struct RecordedPass {
        TextureHandle target_handle = kNullTextureHandle; // 0 = main swapchain/offscreen target
        bool clear_color = false;
        Color clear{0.0f, 0.0f, 0.0f, 1.0f};
        uint32_t width = 0;
        uint32_t height = 0;
        bool is_r8 = false;
        std::vector<RecordedDraw> draws;
    };

    SDL_GPUDevice* device = nullptr;
    SDL_Window* window = nullptr;
    SDL_GPUTextureFormat swapchain_format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    bool bc1_supported = false;
    bool bc3_supported = false;
    bool bc7_supported = false;

    SDL_GPUShader* vs_quad = nullptr;
    SDL_GPUShader* fs_quad = nullptr;
    SDL_GPUShader* fs_quad_ex = nullptr;
    SDL_GPUShader* fs_mask = nullptr;
    SDL_GPUGraphicsPipeline* pso_straight_rgba[4]{};
    SDL_GPUGraphicsPipeline* pso_straight_bgra[4]{};
    SDL_GPUGraphicsPipeline* pso_ex_rgba[4]{};
    SDL_GPUGraphicsPipeline* pso_ex_bgra[4]{};
    SDL_GPUGraphicsPipeline* pso_mask_r8 = nullptr;
    SDL_GPUSampler* sampler = nullptr;
    SDL_GPUSampler* sampler_repeat = nullptr;
    SDL_GPUTexture* white_fallback = nullptr;
    SDL_GPUTexture* color_target = nullptr;
    uint32_t color_target_w = 0;
    uint32_t color_target_h = 0;
    SDL_GPUTexture* offscreen_target = nullptr;
    uint32_t offscreen_target_w = 0;
    uint32_t offscreen_target_h = 0;
    bool in_offscreen_frame = false;
    std::vector<uint8_t>* offscreen_readback_out = nullptr;

    SDL_GPUBuffer* vtx_buf = nullptr;
    size_t vtx_cap_bytes = 0;
    SDL_GPUTransferBuffer* vtx_upload = nullptr;
    size_t vtx_upload_cap = 0;

    SDL_GPUBuffer* idx_buf = nullptr;
    size_t idx_cap_bytes = 0;
    SDL_GPUTransferBuffer* idx_upload = nullptr;
    size_t idx_upload_cap = 0;

    static constexpr size_t kMaxTexUploadChunkBytes = 8u * 1024u * 1024u;
    SDL_GPUTransferBuffer* tex_upload = nullptr;
    size_t tex_upload_cap = 0;
    bool tex_upload_used_this_frame = false;

    SDL_GPUTransferBuffer* download_buf = nullptr;
    size_t download_cap_bytes = 0;
    std::vector<uint8_t> last_capture_rgba;
    uint32_t last_capture_w = 0;
    uint32_t last_capture_h = 0;
    bool color_target_valid = false;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t target_w = 0;
    uint32_t target_h = 0;
    bool in_frame = false;
    bool in_render_target = false;
    TextureHandle offscreen_rt_target = kNullTextureHandle;
    bool target_is_r8 = false;
    bool capture_requested = false;
    bool capturing_frame = false;
    bool has_custom_scissor = false;
    Rect custom_scissor{};
    bool scissor_empty = false;
    bool cur_pass_has_scissor = false;
    SDL_Rect cur_pass_scissor{};
    size_t active_pass_index = 0;

    uint64_t presented_frames = 0;
    TextureHandle next_tex = 1;
    std::unordered_map<TextureHandle, TexEntry> textures;
    std::vector<SDL_GPUTexture*> deferred_destroy_tex;
    std::vector<Vertex2D> frame_verts;
    std::vector<uint32_t> frame_indices;
    std::vector<RecordedPass> frame_passes;

    SDL_GPUGraphicsPipeline* build_pipeline(SDL_GPUShader* fs, SDL_GPUTextureFormat fmt,
                                            const SDL_GPUColorTargetBlendState& blend,
                                            std::string& out_err) const {
        SDL_GPUVertexBufferDescription vbd{};
        vbd.slot = 0;
        vbd.pitch = sizeof(Vertex2D);
        vbd.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        vbd.instance_step_rate = 0;

        SDL_GPUVertexAttribute attrs[3]{};
        attrs[0].location = 0;
        attrs[0].buffer_slot = 0;
        attrs[0].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[0].offset = static_cast<Uint32>(offsetof(Vertex2D, x));
        attrs[1].location = 1;
        attrs[1].buffer_slot = 0;
        attrs[1].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2;
        attrs[1].offset = static_cast<Uint32>(offsetof(Vertex2D, u));
        attrs[2].location = 2;
        attrs[2].buffer_slot = 0;
        attrs[2].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4;
        attrs[2].offset = static_cast<Uint32>(offsetof(Vertex2D, color));

        SDL_GPUColorTargetDescription ctd{};
        ctd.format = fmt;
        ctd.blend_state = blend;

        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vs_quad;
        info.fragment_shader = fs;
        info.vertex_input_state.vertex_buffer_descriptions = &vbd;
        info.vertex_input_state.num_vertex_buffers = 1;
        info.vertex_input_state.vertex_attributes = attrs;
        info.vertex_input_state.num_vertex_attributes = 3;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
        info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
        info.rasterizer_state.front_face = SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE;
        info.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
        info.target_info.color_target_descriptions = &ctd;
        info.target_info.num_color_targets = 1;
        info.target_info.has_depth_stencil_target = false;

        SDL_GPUGraphicsPipeline* pso = SDL_CreateGPUGraphicsPipeline(device, &info);
        if (!pso) {
            out_err = std::string("SDL_CreateGPUGraphicsPipeline failed: ") + SDL_GetError();
        }
        return pso;
    }

    bool ensure_color_target(uint32_t w, uint32_t h) {
        if (w == 0u || h == 0u) return false;
        if (color_target && color_target_w == w && color_target_h == h) return true;
        if (color_target) {
            SDL_ReleaseGPUTexture(device, color_target);
            color_target = nullptr;
        }
        SDL_GPUTextureCreateInfo ci{};
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = w;
        ci.height = h;
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
        color_target = SDL_CreateGPUTexture(device, &ci);
        if (!color_target) return false;
        color_target_w = w;
        color_target_h = h;
        color_target_valid = false;
        return true;
    }

    bool ensure_offscreen_target(uint32_t w, uint32_t h) {
        if (w == 0u || h == 0u) return false;
        if (offscreen_target && offscreen_target_w == w && offscreen_target_h == h) return true;
        if (offscreen_target) {
            SDL_ReleaseGPUTexture(device, offscreen_target);
            offscreen_target = nullptr;
        }
        SDL_GPUTextureCreateInfo ci{};
        ci.type = SDL_GPU_TEXTURETYPE_2D;
        ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = w;
        ci.height = h;
        ci.layer_count_or_depth = 1;
        ci.num_levels = 1;
        ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
        offscreen_target = SDL_CreateGPUTexture(device, &ci);
        if (!offscreen_target) return false;
        offscreen_target_w = w;
        offscreen_target_h = h;
        return true;
    }

    bool ensure_dynamic_buffers(size_t vbytes, size_t ibytes) {
        if (vbytes > vtx_cap_bytes) {
            const size_t new_cap = std::max<size_t>(vbytes, std::max<size_t>(vtx_cap_bytes * 2u, 65536u));
            if (vtx_buf) SDL_ReleaseGPUBuffer(device, vtx_buf);
            SDL_GPUBufferCreateInfo bi{};
            bi.usage = SDL_GPU_BUFFERUSAGE_VERTEX;
            bi.size = static_cast<Uint32>(new_cap);
            vtx_buf = SDL_CreateGPUBuffer(device, &bi);
            if (!vtx_buf) return false;
            vtx_cap_bytes = new_cap;
        }
        if (vbytes > vtx_upload_cap) {
            const size_t new_cap = std::max<size_t>(vbytes, std::max<size_t>(vtx_upload_cap * 2u, 65536u));
            if (vtx_upload) SDL_ReleaseGPUTransferBuffer(device, vtx_upload);
            SDL_GPUTransferBufferCreateInfo ti{};
            ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            ti.size = static_cast<Uint32>(new_cap);
            vtx_upload = SDL_CreateGPUTransferBuffer(device, &ti);
            if (!vtx_upload) return false;
            vtx_upload_cap = new_cap;
        }
        if (ibytes > idx_cap_bytes) {
            const size_t new_cap = std::max<size_t>(ibytes, std::max<size_t>(idx_cap_bytes * 2u, 65536u));
            if (idx_buf) SDL_ReleaseGPUBuffer(device, idx_buf);
            SDL_GPUBufferCreateInfo bi{};
            bi.usage = SDL_GPU_BUFFERUSAGE_INDEX;
            bi.size = static_cast<Uint32>(new_cap);
            idx_buf = SDL_CreateGPUBuffer(device, &bi);
            if (!idx_buf) return false;
            idx_cap_bytes = new_cap;
        }
        if (ibytes > idx_upload_cap) {
            const size_t new_cap = std::max<size_t>(ibytes, std::max<size_t>(idx_upload_cap * 2u, 65536u));
            if (idx_upload) SDL_ReleaseGPUTransferBuffer(device, idx_upload);
            SDL_GPUTransferBufferCreateInfo ti{};
            ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            ti.size = static_cast<Uint32>(new_cap);
            idx_upload = SDL_CreateGPUTransferBuffer(device, &ti);
            if (!idx_upload) return false;
            idx_upload_cap = new_cap;
        }
        return true;
    }

    bool ensure_download_buffer(size_t nbytes) {
        if (nbytes <= download_cap_bytes && download_buf) return true;
        if (download_buf) SDL_ReleaseGPUTransferBuffer(device, download_buf);
        SDL_GPUTransferBufferCreateInfo ti{};
        ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        ti.size = static_cast<Uint32>(nbytes);
        download_buf = SDL_CreateGPUTransferBuffer(device, &ti);
        if (!download_buf) {
            download_cap_bytes = 0;
            return false;
        }
        download_cap_bytes = nbytes;
        return true;
    }

    bool ensure_tex_upload_buffer(size_t nbytes) {
        const size_t want = std::min(std::max<size_t>(nbytes, 64u * 1024u), kMaxTexUploadChunkBytes);
        if (tex_upload && tex_upload_cap >= want) return true;
        if (tex_upload) {
            SDL_ReleaseGPUTransferBuffer(device, tex_upload);
            tex_upload = nullptr;
            tex_upload_cap = 0;
        }
        SDL_GPUTransferBufferCreateInfo ti{};
        ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        ti.size = static_cast<Uint32>(want);
        tex_upload = SDL_CreateGPUTransferBuffer(device, &ti);
        if (!tex_upload) return false;
        tex_upload_cap = want;
        return true;
    }

    void release_tex_upload_buffer() {
        if (tex_upload && device) {
            SDL_ReleaseGPUTransferBuffer(device, tex_upload);
        }
        tex_upload = nullptr;
        tex_upload_cap = 0;
    }

    bool upload_texture_bytes_immediate(SDL_GPUTexture* tex, uint32_t w, uint32_t h,
                                        std::span<const uint8_t> data, size_t nbytes,
                                        bool tightly_packed, uint32_t block_h = 1u,
                                        size_t row_pitch_bytes = 0u) {
        if (nbytes == 0u || nbytes > static_cast<size_t>(std::numeric_limits<Uint32>::max()) ||
            data.size() < nbytes || w == 0u || h == 0u) {
            return false;
        }
        if (block_h == 0u) block_h = 1u;
        const size_t total_block_rows = (static_cast<size_t>(h) + block_h - 1u) / block_h;
        if (row_pitch_bytes == 0u) {
            row_pitch_bytes = nbytes / std::max<size_t>(1u, total_block_rows);
        }
        if (row_pitch_bytes == 0u || !ensure_tex_upload_buffer(std::min(nbytes, kMaxTexUploadChunkBytes))) {
            return false;
        }
        tex_upload_used_this_frame = true;

        // Upload in horizontal row/block strips capped at kMaxTexUploadChunkBytes (8 MB) and wait
        // on the copy fence per strip so burst uploads (e.g. 700+ MB of BC7 atlases in one frame)
        // never keep hundreds of MB of in-flight staging buffers alive simultaneously on Metal.
        const size_t max_rows_per_chunk =
            std::max<size_t>(1u, tex_upload_cap / row_pitch_bytes);
        const bool can_chunk =
            !in_frame && (nbytes > tex_upload_cap) && (row_pitch_bytes <= tex_upload_cap);
        const size_t wait_threshold = 256u * 1024u;

        if (!can_chunk && nbytes > tex_upload_cap) {
            // Single-row fallback if a single compressed/RGBA row ever exceeds 8 MB.
            SDL_GPUTransferBufferCreateInfo ti{};
            ti.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
            ti.size = static_cast<Uint32>(nbytes);
            SDL_GPUTransferBuffer* tb = SDL_CreateGPUTransferBuffer(device, &ti);
            if (!tb) return false;
            void* mapped = SDL_MapGPUTransferBuffer(device, tb, false);
            if (!mapped) {
                SDL_ReleaseGPUTransferBuffer(device, tb);
                return false;
            }
            std::memcpy(mapped, data.data(), nbytes);
            SDL_UnmapGPUTransferBuffer(device, tb);
            SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
            if (!cmd) {
                SDL_ReleaseGPUTransferBuffer(device, tb);
                return false;
            }
            SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd);
            if (!cp) {
                (void)SDL_CancelGPUCommandBuffer(cmd);
                SDL_ReleaseGPUTransferBuffer(device, tb);
                return false;
            }
            SDL_GPUTextureTransferInfo src{};
            src.transfer_buffer = tb;
            src.offset = 0;
            src.pixels_per_row = tightly_packed ? 0u : w;
            src.rows_per_layer = tightly_packed ? 0u : h;
            SDL_GPUTextureRegion dst{};
            dst.texture = tex;
            dst.w = w;
            dst.h = h;
            dst.d = 1;
            SDL_UploadToGPUTexture(cp, &src, &dst, false);
            SDL_EndGPUCopyPass(cp);
            bool ok = false;
            if (SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd)) {
                (void)SDL_WaitForGPUFences(device, true, &fence, 1u);
                SDL_ReleaseGPUFence(device, fence);
                ok = true;
            }
            SDL_ReleaseGPUTransferBuffer(device, tb);
            return ok;
        }

        size_t block_row = 0u;
        while (block_row < total_block_rows) {
            const size_t chunk_block_rows =
                can_chunk ? std::min(max_rows_per_chunk, total_block_rows - block_row)
                          : total_block_rows;
            const uint32_t dst_y = static_cast<uint32_t>(block_row * block_h);
            const uint32_t chunk_h =
                std::min<uint32_t>(static_cast<uint32_t>(chunk_block_rows * block_h), h - dst_y);
            const size_t src_off = block_row * row_pitch_bytes;
            const size_t chunk_bytes = std::min(chunk_block_rows * row_pitch_bytes, nbytes - src_off);
            if (chunk_bytes == 0u || chunk_h == 0u) break;

            void* mapped = SDL_MapGPUTransferBuffer(device, tex_upload, true);
            if (!mapped) return false;
            std::memcpy(mapped, data.data() + src_off, chunk_bytes);
            SDL_UnmapGPUTransferBuffer(device, tex_upload);

            SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
            if (!cmd) return false;
            SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd);
            if (!cp) {
                (void)SDL_CancelGPUCommandBuffer(cmd);
                return false;
            }
            SDL_GPUTextureTransferInfo src{};
            src.transfer_buffer = tex_upload;
            src.offset = 0;
            src.pixels_per_row = tightly_packed ? 0u : w;
            src.rows_per_layer = tightly_packed ? 0u : chunk_h;
            SDL_GPUTextureRegion dst{};
            dst.texture = tex;
            dst.y = dst_y;
            dst.w = w;
            dst.h = chunk_h;
            dst.d = 1;
            SDL_UploadToGPUTexture(cp, &src, &dst, false);
            SDL_EndGPUCopyPass(cp);

            const bool wait_now = can_chunk || (chunk_bytes >= wait_threshold) ||
                                  (block_row + chunk_block_rows < total_block_rows);
            if (wait_now) {
                SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
                if (!fence) return false;
                (void)SDL_WaitForGPUFences(device, true, &fence, 1u);
                SDL_ReleaseGPUFence(device, fence);
            } else {
                if (!SDL_SubmitGPUCommandBuffer(cmd)) return false;
            }
            block_row += chunk_block_rows;
        }
        return true;
    }

    bool upload_texture_strip_immediate(SDL_GPUTexture* tex, uint32_t w, uint32_t y_offset,
                                        uint32_t chunk_h, std::span<const uint8_t> data,
                                        size_t nbytes, bool tightly_packed) {
        if (!tex || w == 0u || chunk_h == 0u || nbytes == 0u ||
            nbytes > static_cast<size_t>(std::numeric_limits<Uint32>::max()) ||
            data.size() < nbytes || !ensure_tex_upload_buffer(nbytes)) {
            return false;
        }
        tex_upload_used_this_frame = true;
        if (nbytes > tex_upload_cap) return false;
        void* mapped = SDL_MapGPUTransferBuffer(device, tex_upload, true);
        if (!mapped) return false;
        std::memcpy(mapped, data.data(), nbytes);
        SDL_UnmapGPUTransferBuffer(device, tex_upload);

        SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(device);
        if (!cmd) return false;
        SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd);
        if (!cp) {
            (void)SDL_CancelGPUCommandBuffer(cmd);
            return false;
        }
        SDL_GPUTextureTransferInfo src{};
        src.transfer_buffer = tex_upload;
        src.offset = 0;
        src.pixels_per_row = tightly_packed ? 0u : w;
        src.rows_per_layer = tightly_packed ? 0u : chunk_h;
        SDL_GPUTextureRegion dst{};
        dst.texture = tex;
        dst.y = y_offset;
        dst.w = w;
        dst.h = chunk_h;
        dst.d = 1;
        SDL_UploadToGPUTexture(cp, &src, &dst, false);
        SDL_EndGPUCopyPass(cp);
        SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
        if (!fence) return false;
        (void)SDL_WaitForGPUFences(device, true, &fence, 1u);
        SDL_ReleaseGPUFence(device, fence);
        return true;
    }

    bool upload_texture_immediate(SDL_GPUTexture* tex, uint32_t w, uint32_t h,
                                  std::span<const uint8_t> rgba) {
        const size_t row_bytes = static_cast<size_t>(w) * 4u;
        const size_t nbytes = row_bytes * static_cast<size_t>(h);
        return upload_texture_bytes_immediate(tex, w, h, rgba, nbytes, false, 1u, row_bytes);
    }

    void update_scissor_state(const Rect* rect) {
        if (target_w == 0u || target_h == 0u) {
            scissor_empty = true;
            cur_pass_has_scissor = false;
            return;
        }
        if (!rect) {
            scissor_empty = false;
            cur_pass_has_scissor = false;
            return;
        }
        const double sx = (width > 0u && !in_render_target)
                              ? (static_cast<double>(target_w) / static_cast<double>(width))
                              : 1.0;
        const double sy = (height > 0u && !in_render_target)
                              ? (static_cast<double>(target_h) / static_cast<double>(height))
                              : 1.0;
        const double fw = static_cast<double>(target_w);
        const double fh = static_cast<double>(target_h);
        const double x0 = std::clamp(std::floor(static_cast<double>(rect->x) * sx), 0.0, fw);
        const double y0 = std::clamp(std::floor(static_cast<double>(rect->y) * sy), 0.0, fh);
        const double x1 =
            std::clamp(std::ceil(static_cast<double>(rect->x + rect->width) * sx), 0.0, fw);
        const double y1 =
            std::clamp(std::ceil(static_cast<double>(rect->y + rect->height) * sy), 0.0, fh);
        if (x1 <= x0 || y1 <= y0) {
            scissor_empty = true;
            cur_pass_has_scissor = false;
            return;
        }
        scissor_empty = false;
        cur_pass_has_scissor = true;
        cur_pass_scissor = SDL_Rect{static_cast<int>(x0), static_cast<int>(y0),
                                    static_cast<int>(x1 - x0), static_cast<int>(y1 - y0)};
    }

    void flush_deferred_destroys() {
        for (SDL_GPUTexture* t : deferred_destroy_tex) {
            if (t) SDL_ReleaseGPUTexture(device, t);
        }
        deferred_destroy_tex.clear();
    }
};

SdlGpuRenderBackend::SdlGpuRenderBackend() : impl_(std::make_unique<Impl>()) {}

SdlGpuRenderBackend::~SdlGpuRenderBackend() {
    shutdown();
}

Result<void> SdlGpuRenderBackend::initialize(uint32_t width, uint32_t height) {
    if (impl_->device) {
        resize(width, height);
        return Result<void>::ok();
    }
    const SDL_GPUShaderFormat want_formats =
        SDL_GPU_SHADERFORMAT_MSL | SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_DXIL;
    impl_->device = SDL_CreateGPUDevice(want_formats, false, nullptr);
    if (!impl_->device) {
        return Result<void>::fail(ErrorCode::Unsupported,
                                  std::string("SDL_CreateGPUDevice failed: ") + SDL_GetError());
    }

    const SDL_GPUShaderFormat supported = SDL_GetGPUShaderFormats(impl_->device);
    if ((supported & SDL_GPU_SHADERFORMAT_MSL) == 0u) {
        SDL_DestroyGPUDevice(impl_->device);
        impl_->device = nullptr;
        return Result<void>::fail(
            ErrorCode::Unsupported,
            "SdlGpuRenderBackend currently ships runtime MSL shaders only (SPIR-V/DXIL pending)");
    }

    impl_->bc1_supported = SDL_GPUTextureSupportsFormat(
        impl_->device, SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_SAMPLER);
    impl_->bc3_supported = SDL_GPUTextureSupportsFormat(
        impl_->device, SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_SAMPLER);
    impl_->bc7_supported = SDL_GPUTextureSupportsFormat(
        impl_->device, SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREUSAGE_SAMPLER);

    auto create_msl_shader = [&](const char* entry, SDL_GPUShaderStage stage,
                                 Uint32 num_samplers, Uint32 num_uniforms) -> SDL_GPUShader* {
        SDL_GPUShaderCreateInfo ci{};
        ci.code_size = std::strlen(kQuadShaderMsl) + 1u;
        ci.code = reinterpret_cast<const Uint8*>(kQuadShaderMsl);
        ci.entrypoint = entry;
        ci.format = SDL_GPU_SHADERFORMAT_MSL;
        ci.stage = stage;
        ci.num_samplers = num_samplers;
        ci.num_uniform_buffers = num_uniforms;
        return SDL_CreateGPUShader(impl_->device, &ci);
    };

    impl_->vs_quad = create_msl_shader("vs_quad", SDL_GPU_SHADERSTAGE_VERTEX, 0u, 1u);
    impl_->fs_quad = create_msl_shader("fs_quad", SDL_GPU_SHADERSTAGE_FRAGMENT, 1u, 0u);
    impl_->fs_quad_ex = create_msl_shader("fs_quad_ex", SDL_GPU_SHADERSTAGE_FRAGMENT, 2u, 1u);
    impl_->fs_mask = create_msl_shader("fs_mask_write", SDL_GPU_SHADERSTAGE_FRAGMENT, 2u, 1u);
    if (!impl_->vs_quad || !impl_->fs_quad || !impl_->fs_quad_ex || !impl_->fs_mask) {
        const std::string msg = std::string("SDL_CreateGPUShader failed: ") + SDL_GetError();
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, msg);
    }

    const BlendMode modes[4]{BlendMode::Alpha, BlendMode::Additive, BlendMode::Multiply,
                             BlendMode::Screen};
    std::string pso_err;
    for (int mi = 0; mi < 4; ++mi) {
        const auto sb = make_straight_blend(modes[mi]);
        const auto pb = make_premul_blend(modes[mi]);
        impl_->pso_straight_rgba[mi] =
            impl_->build_pipeline(impl_->fs_quad, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, sb, pso_err);
        impl_->pso_straight_bgra[mi] =
            impl_->build_pipeline(impl_->fs_quad, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, sb, pso_err);
        impl_->pso_ex_rgba[mi] = impl_->build_pipeline(
            impl_->fs_quad_ex, SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, pb, pso_err);
        impl_->pso_ex_bgra[mi] = impl_->build_pipeline(
            impl_->fs_quad_ex, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, pb, pso_err);
        if (!impl_->pso_straight_rgba[mi] || !impl_->pso_straight_bgra[mi] ||
            !impl_->pso_ex_rgba[mi] || !impl_->pso_ex_bgra[mi]) {
            shutdown();
            return Result<void>::fail(ErrorCode::InternalError, pso_err);
        }
    }
    impl_->pso_mask_r8 = impl_->build_pipeline(
        impl_->fs_mask, SDL_GPU_TEXTUREFORMAT_R8_UNORM, make_premul_blend(BlendMode::Alpha),
        pso_err);
    if (!impl_->pso_mask_r8) {
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, pso_err);
    }

    SDL_GPUSamplerCreateInfo sci{};
    sci.min_filter = SDL_GPU_FILTER_LINEAR;
    sci.mag_filter = SDL_GPU_FILTER_LINEAR;
    sci.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    sci.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sci.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sci.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    impl_->sampler = SDL_CreateGPUSampler(impl_->device, &sci);
    if (!impl_->sampler) {
        const std::string msg = std::string("SDL_CreateGPUSampler failed: ") + SDL_GetError();
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, msg);
    }
    sci.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    sci.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    sci.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    impl_->sampler_repeat = SDL_CreateGPUSampler(impl_->device, &sci);
    if (!impl_->sampler_repeat) {
        const std::string msg = std::string("SDL_CreateGPUSampler(repeat) failed: ") + SDL_GetError();
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, msg);
    }

    SDL_GPUTextureCreateInfo wci{};
    wci.type = SDL_GPU_TEXTURETYPE_2D;
    wci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    wci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    wci.width = 1;
    wci.height = 1;
    wci.layer_count_or_depth = 1;
    wci.num_levels = 1;
    wci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    impl_->white_fallback = SDL_CreateGPUTexture(impl_->device, &wci);
    const uint8_t white[4]{255, 255, 255, 255};
    if (!impl_->white_fallback || !impl_->upload_texture_immediate(impl_->white_fallback, 1u, 1u, white)) {
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, "Failed to create white fallback texture");
    }

    impl_->width = std::max<uint32_t>(1u, width);
    impl_->height = std::max<uint32_t>(1u, height);
    if (!impl_->ensure_color_target(impl_->width, impl_->height)) {
        shutdown();
        return Result<void>::fail(ErrorCode::InternalError, "Failed to create offscreen color target");
    }
    return Result<void>::ok();
}

void SdlGpuRenderBackend::resize(uint32_t width, uint32_t height) {
    if (!impl_ || !impl_->device || width == 0u || height == 0u) return;
    impl_->width = width;
    impl_->height = height;
    if (!impl_->window) {
        (void)impl_->ensure_color_target(width, height);
    }
}

Result<void> SdlGpuRenderBackend::attach_window(void* sdl_window) {
    if (!impl_ || !impl_->device) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "SdlGpuRenderBackend must be initialized before attach_window");
    }
    if (impl_->window) {
        SDL_ReleaseWindowFromGPUDevice(impl_->device, impl_->window);
        impl_->window = nullptr;
    }
    if (!sdl_window) {
        return Result<void>::ok();
    }
    auto* win = static_cast<SDL_Window*>(sdl_window);
    if (!SDL_ClaimWindowForGPUDevice(impl_->device, win)) {
        return Result<void>::fail(
            ErrorCode::InternalError,
            std::string("SDL_ClaimWindowForGPUDevice failed: ") + SDL_GetError());
    }
    impl_->window = win;
    impl_->swapchain_format = SDL_GetGPUSwapchainTextureFormat(impl_->device, win);
    return Result<void>::ok();
}

uint64_t SdlGpuRenderBackend::presented_frames() const noexcept {
    return impl_ ? impl_->presented_frames : 0u;
}

void SdlGpuRenderBackend::dump_memory_stats() const {
    if (!impl_) return;
    size_t tex_sampled_bytes = 0u, tex_rt_bytes = 0u;
    size_t sampled_cnt = 0u, rt_cnt = 0u;
    size_t bc1_b = 0u, bc3_b = 0u, bc7_b = 0u, rgba_b = 0u, r8_b = 0u;
    for (const auto& [h, e] : impl_->textures) {
        (void)h;
        const size_t sz =
            static_cast<size_t>(SDL_CalculateGPUTextureFormatSize(e.format, e.width, e.height, 1u));
        if (e.is_rt) {
            tex_rt_bytes += sz;
            ++rt_cnt;
        } else {
            tex_sampled_bytes += sz;
            ++sampled_cnt;
        }
        switch (e.format) {
            case SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM: bc1_b += sz; break;
            case SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM: bc3_b += sz; break;
            case SDL_GPU_TEXTUREFORMAT_BC7_RGBA_UNORM: bc7_b += sz; break;
            case SDL_GPU_TEXTUREFORMAT_R8_UNORM: r8_b += sz; break;
            default: rgba_b += sz; break;
        }
    }
    const size_t ct_b = impl_->color_target
                            ? static_cast<size_t>(impl_->color_target_w) * impl_->color_target_h * 4u
                            : 0u;
    const size_t off_b = impl_->offscreen_target
                             ? static_cast<size_t>(impl_->offscreen_target_w) *
                                   impl_->offscreen_target_h * 4u
                             : 0u;
    const size_t total_gpu = tex_sampled_bytes + tex_rt_bytes + ct_b + off_b +
                             impl_->vtx_cap_bytes + impl_->idx_cap_bytes + impl_->vtx_upload_cap +
                             impl_->idx_upload_cap + impl_->tex_upload_cap +
                             impl_->download_cap_bytes;
    std::printf("[MEM-SDLGPU] total=%.2fMB sampled=%zu(%.2fMB) rt=%zu(%.2fMB) "
                "fmt[BC1=%.2f BC3=%.2f BC7=%.2f RGBA=%.2f R8=%.2f] "
                "color_t=%ux%u(%.2fMB) offscreen_t=%ux%u(%.2fMB) "
                "dyn=%.2fMB tex_up=%.2fMB dl=%.2fMB last_cap=%.2fMB\n",
                static_cast<double>(total_gpu) / (1024.0 * 1024.0), sampled_cnt,
                static_cast<double>(tex_sampled_bytes) / (1024.0 * 1024.0), rt_cnt,
                static_cast<double>(tex_rt_bytes) / (1024.0 * 1024.0),
                static_cast<double>(bc1_b) / (1024.0 * 1024.0),
                static_cast<double>(bc3_b) / (1024.0 * 1024.0),
                static_cast<double>(bc7_b) / (1024.0 * 1024.0),
                static_cast<double>(rgba_b) / (1024.0 * 1024.0),
                static_cast<double>(r8_b) / (1024.0 * 1024.0), impl_->color_target_w,
                impl_->color_target_h, static_cast<double>(ct_b) / (1024.0 * 1024.0),
                impl_->offscreen_target_w, impl_->offscreen_target_h,
                static_cast<double>(off_b) / (1024.0 * 1024.0),
                static_cast<double>(impl_->vtx_cap_bytes + impl_->idx_cap_bytes +
                                    impl_->vtx_upload_cap + impl_->idx_upload_cap) /
                    (1024.0 * 1024.0),
                static_cast<double>(impl_->tex_upload_cap) / (1024.0 * 1024.0),
                static_cast<double>(impl_->download_cap_bytes) / (1024.0 * 1024.0),
                static_cast<double>(impl_->last_capture_rgba.size()) / (1024.0 * 1024.0));
}

Result<TextureHandle> SdlGpuRenderBackend::create_texture_rgba8(
    uint32_t width, uint32_t height, std::span<const uint8_t> rgba_pixels) {
    if (!impl_ || !impl_->device) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "SdlGpuRenderBackend not initialized");
    }
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (width == 0u || height == 0u || rgba_pixels.size() < expected) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "Invalid RGBA8 texture buffer");
    }
    SDL_GPUTextureCreateInfo ci{};
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = width;
    ci.height = height;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture* tex = SDL_CreateGPUTexture(impl_->device, &ci);
    if (!tex) {
        return Result<TextureHandle>::fail(
            ErrorCode::InternalError, std::string("SDL_CreateGPUTexture failed: ") + SDL_GetError());
    }
    if (!impl_->upload_texture_immediate(tex, width, height, rgba_pixels)) {
        SDL_ReleaseGPUTexture(impl_->device, tex);
        return Result<TextureHandle>::fail(ErrorCode::InternalError, "SDL_gpu texture upload failed");
    }
    const TextureHandle h = impl_->next_tex++;
    impl_->textures.emplace(h, Impl::TexEntry{tex, width, height, ci.format, false, false});
    return Result<TextureHandle>::ok(h);
}

bool SdlGpuRenderBackend::update_texture_rgba8(TextureHandle handle, uint32_t width,
                                               uint32_t height,
                                               std::span<const uint8_t> rgba_pixels) {
    if (!impl_ || !impl_->device || handle == kNullTextureHandle) return false;
    auto it = impl_->textures.find(handle);
    if (it == impl_->textures.end()) return false;
    auto& entry = it->second;
    if (!entry.tex || entry.is_rt || entry.width != width || entry.height != height ||
        entry.format != SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM) {
        return false;
    }
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
    if (width == 0u || height == 0u || rgba_pixels.size() < expected) return false;
    return impl_->upload_texture_immediate(entry.tex, width, height, rgba_pixels);
}

bool SdlGpuRenderBackend::supports_compressed_texture(
    CompressedTextureFormat format) const noexcept {
    if (!impl_ || !impl_->device) return false;
    switch (format) {
        case CompressedTextureFormat::BC1_RGBA: return impl_->bc1_supported;
        case CompressedTextureFormat::BC3_RGBA: return impl_->bc3_supported;
        case CompressedTextureFormat::BC7_RGBA: return impl_->bc7_supported;
    }
    return false;
}

Result<TextureHandle> SdlGpuRenderBackend::create_texture_compressed(
    uint32_t width, uint32_t height, CompressedTextureFormat format,
    std::span<const uint8_t> block_data, bool origin_bottom_left) {
    if (!impl_ || !impl_->device) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "SdlGpuRenderBackend not initialized");
    }
    if (!supports_compressed_texture(format)) {
        return Result<TextureHandle>::fail(ErrorCode::Unsupported,
                                           "Compressed texture format not supported by GPU device");
    }
    if (width == 0u || height == 0u || (width % 4u) != 0u || (height % 4u) != 0u) {
        return Result<TextureHandle>::fail(
            ErrorCode::InvalidArgument,
            "Compressed BCn texture dimensions must be non-zero multiples of 4");
    }
    const SDL_GPUTextureFormat sdl_fmt = to_sdl_compressed_format(format);
    if (sdl_fmt == SDL_GPU_TEXTUREFORMAT_INVALID) {
        return Result<TextureHandle>::fail(ErrorCode::Unsupported, "Unknown compressed format");
    }
    const Uint32 expected = SDL_CalculateGPUTextureFormatSize(sdl_fmt, width, height, 1u);
    if (expected == 0u || block_data.size() < static_cast<size_t>(expected)) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "Compressed texture buffer smaller than mip-0 size");
    }
    SDL_GPUTextureCreateInfo ci{};
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = sdl_fmt;
    ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = width;
    ci.height = height;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture* tex = SDL_CreateGPUTexture(impl_->device, &ci);
    if (!tex) {
        return Result<TextureHandle>::fail(
            ErrorCode::InternalError,
            std::string("SDL_CreateGPUTexture(BCn) failed: ") + SDL_GetError());
    }
    const size_t block_bytes =
        (format == CompressedTextureFormat::BC1_RGBA) ? 8u : 16u;
    const size_t block_row_bytes = (static_cast<size_t>(width) / 4u) * block_bytes;
    if (!impl_->upload_texture_bytes_immediate(tex, width, height, block_data,
                                               static_cast<size_t>(expected), true, 4u,
                                               block_row_bytes)) {
        SDL_ReleaseGPUTexture(impl_->device, tex);
        return Result<TextureHandle>::fail(ErrorCode::InternalError,
                                           "SDL_gpu compressed texture upload failed");
    }
    const TextureHandle h = impl_->next_tex++;
    impl_->textures.emplace(
        h, Impl::TexEntry{tex, width, height, sdl_fmt, false, origin_bottom_left});
    return Result<TextureHandle>::ok(h);
}

bool SdlGpuRenderBackend::supports_streaming_compressed_upload() const noexcept {
    return impl_ && impl_->device != nullptr;
}

Result<TextureHandle> SdlGpuRenderBackend::create_texture_compressed_empty(
    uint32_t width, uint32_t height, CompressedTextureFormat format, bool origin_bottom_left) {
    if (!impl_ || !impl_->device) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "SdlGpuRenderBackend not initialized");
    }
    if (!supports_compressed_texture(format)) {
        return Result<TextureHandle>::fail(ErrorCode::Unsupported,
                                           "Compressed texture format not supported by GPU device");
    }
    if (width == 0u || height == 0u || (width % 4u) != 0u || (height % 4u) != 0u) {
        return Result<TextureHandle>::fail(
            ErrorCode::InvalidArgument,
            "Compressed BCn texture dimensions must be non-zero multiples of 4");
    }
    const SDL_GPUTextureFormat sdl_fmt = to_sdl_compressed_format(format);
    if (sdl_fmt == SDL_GPU_TEXTUREFORMAT_INVALID) {
        return Result<TextureHandle>::fail(ErrorCode::Unsupported, "Unknown compressed format");
    }
    SDL_GPUTextureCreateInfo ci{};
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = sdl_fmt;
    ci.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = width;
    ci.height = height;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture* tex = SDL_CreateGPUTexture(impl_->device, &ci);
    if (!tex) {
        return Result<TextureHandle>::fail(
            ErrorCode::InternalError,
            std::string("SDL_CreateGPUTexture(BCn-stream) failed: ") + SDL_GetError());
    }
    const TextureHandle h = impl_->next_tex++;
    impl_->textures.emplace(
        h, Impl::TexEntry{tex, width, height, sdl_fmt, false, origin_bottom_left});
    return Result<TextureHandle>::ok(h);
}

bool SdlGpuRenderBackend::upload_texture_compressed_rows(TextureHandle handle, uint32_t y_offset,
                                                         uint32_t height_rows,
                                                         std::span<const uint8_t> block_data) {
    if (!impl_ || !impl_->device || impl_->in_frame || handle == kNullTextureHandle) return false;
    auto it = impl_->textures.find(handle);
    if (it == impl_->textures.end() || !it->second.tex) return false;
    const auto& e = it->second;
    if ((y_offset % 4u) != 0u || (height_rows % 4u) != 0u || height_rows == 0u ||
        y_offset >= e.height || height_rows > e.height - y_offset) {
        return false;
    }
    const Uint32 expected = SDL_CalculateGPUTextureFormatSize(e.format, e.width, height_rows, 1u);
    if (expected == 0u || block_data.size() < static_cast<size_t>(expected)) return false;
    return impl_->upload_texture_strip_immediate(e.tex, e.width, y_offset, height_rows, block_data,
                                                 static_cast<size_t>(expected), true);
}

Result<TextureHandle> SdlGpuRenderBackend::create_render_target(uint32_t width, uint32_t height,
                                                                bool single_channel) {
    if (!impl_ || !impl_->device) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "SdlGpuRenderBackend not initialized");
    }
    if (width == 0u || height == 0u) {
        return Result<TextureHandle>::fail(ErrorCode::InvalidArgument,
                                           "Render target size must be non-zero");
    }
    SDL_GPUTextureCreateInfo ci{};
    ci.type = SDL_GPU_TEXTURETYPE_2D;
    ci.format = single_channel ? SDL_GPU_TEXTUREFORMAT_R8_UNORM : SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
    ci.width = width;
    ci.height = height;
    ci.layer_count_or_depth = 1;
    ci.num_levels = 1;
    ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    SDL_GPUTexture* tex = SDL_CreateGPUTexture(impl_->device, &ci);
    if (!tex) {
        return Result<TextureHandle>::fail(
            ErrorCode::InternalError,
            std::string("SDL_CreateGPUTexture(RT) failed: ") + SDL_GetError());
    }
    const TextureHandle h = impl_->next_tex++;
    impl_->textures.emplace(h, Impl::TexEntry{tex, width, height, ci.format, true, false});
    return Result<TextureHandle>::ok(h);
}

void SdlGpuRenderBackend::destroy_texture(TextureHandle handle) {
    if (!impl_) return;
    auto it = impl_->textures.find(handle);
    if (it == impl_->textures.end()) return;
    if (impl_->in_frame) {
        impl_->deferred_destroy_tex.push_back(it->second.tex);
    } else if (impl_->device && it->second.tex) {
        SDL_ReleaseGPUTexture(impl_->device, it->second.tex);
    }
    impl_->textures.erase(it);
}

void SdlGpuRenderBackend::request_frame_capture() {
    if (impl_) impl_->capture_requested = true;
}

void SdlGpuRenderBackend::begin_frame(const FrameClearParams& clear) {
    if (!impl_ || !impl_->device) return;
    impl_->frame_verts.clear();
    impl_->frame_indices.clear();
    impl_->frame_passes.clear();
    impl_->capturing_frame = impl_->capture_requested;
    impl_->capture_requested = false;
    impl_->in_frame = true;
    impl_->in_offscreen_frame = false;
    impl_->offscreen_readback_out = nullptr;
    impl_->in_render_target = false;
    impl_->target_is_r8 = false;
    impl_->target_w = impl_->width;
    impl_->target_h = impl_->height;
    impl_->has_custom_scissor = false;
    impl_->scissor_empty = false;
    impl_->cur_pass_has_scissor = false;

    Impl::RecordedPass main_pass{};
    main_pass.target_handle = kNullTextureHandle;
    main_pass.clear_color = clear.clear_color;
    main_pass.clear = clear.color;
    main_pass.width = impl_->width;
    main_pass.height = impl_->height;
    main_pass.is_r8 = false;
    impl_->frame_passes.push_back(std::move(main_pass));
    impl_->active_pass_index = 0u;
}

bool SdlGpuRenderBackend::begin_offscreen_frame(uint32_t width, uint32_t height,
                                                const Color& clear) {
    if (!impl_ || !impl_->device || impl_->in_frame || width == 0u || height == 0u) return false;
    if (!impl_->ensure_offscreen_target(width, height)) return false;
    impl_->frame_verts.clear();
    impl_->frame_indices.clear();
    impl_->frame_passes.clear();
    impl_->capturing_frame = false;
    impl_->in_frame = true;
    impl_->in_offscreen_frame = true;
    impl_->offscreen_rt_target = kNullTextureHandle;
    impl_->offscreen_readback_out = nullptr;
    impl_->in_render_target = false;
    impl_->target_is_r8 = false;
    impl_->target_w = width;
    impl_->target_h = height;
    impl_->has_custom_scissor = false;
    impl_->scissor_empty = false;
    impl_->cur_pass_has_scissor = false;

    Impl::RecordedPass main_pass{};
    main_pass.target_handle = kNullTextureHandle;
    main_pass.clear_color = true;
    main_pass.clear = clear;
    main_pass.width = width;
    main_pass.height = height;
    main_pass.is_r8 = false;
    impl_->frame_passes.push_back(std::move(main_pass));
    impl_->active_pass_index = 0u;
    return true;
}

bool SdlGpuRenderBackend::end_offscreen_frame_readback(std::vector<uint8_t>& out_rgba) {
    out_rgba.clear();
    if (!impl_ || !impl_->device || !impl_->in_frame || !impl_->in_offscreen_frame) return false;
    impl_->offscreen_readback_out = &out_rgba;
    end_frame();
    impl_->offscreen_readback_out = nullptr;
    impl_->in_offscreen_frame = false;
    const size_t expected =
        static_cast<size_t>(impl_->offscreen_target_w) *
        static_cast<size_t>(impl_->offscreen_target_h) * 4u;
    return expected > 0u && out_rgba.size() == expected;
}

bool SdlGpuRenderBackend::begin_offscreen_render_target(TextureHandle target, const Color& clear) {
    if (!impl_ || !impl_->device || impl_->in_frame || target == kNullTextureHandle) return false;
    auto it = impl_->textures.find(target);
    if (it == impl_->textures.end() || !it->second.is_rt || !it->second.tex ||
        it->second.width == 0u || it->second.height == 0u) {
        return false;
    }
    impl_->frame_verts.clear();
    impl_->frame_indices.clear();
    impl_->frame_passes.clear();
    impl_->capturing_frame = false;
    impl_->in_frame = true;
    impl_->in_offscreen_frame = true;
    impl_->offscreen_rt_target = target;
    impl_->offscreen_readback_out = nullptr;
    impl_->in_render_target = false;
    impl_->target_is_r8 = (it->second.format == SDL_GPU_TEXTUREFORMAT_R8_UNORM);
    impl_->target_w = it->second.width;
    impl_->target_h = it->second.height;
    impl_->has_custom_scissor = false;
    impl_->scissor_empty = false;
    impl_->cur_pass_has_scissor = false;

    Impl::RecordedPass main_pass{};
    main_pass.target_handle = target;
    main_pass.clear_color = true;
    main_pass.clear = clear;
    main_pass.width = it->second.width;
    main_pass.height = it->second.height;
    main_pass.is_r8 = impl_->target_is_r8;
    impl_->frame_passes.push_back(std::move(main_pass));
    impl_->active_pass_index = 0u;
    return true;
}

bool SdlGpuRenderBackend::end_offscreen_render_target() {
    if (!impl_ || !impl_->device || !impl_->in_frame || !impl_->in_offscreen_frame ||
        impl_->offscreen_rt_target == kNullTextureHandle) {
        return false;
    }
    impl_->offscreen_readback_out = nullptr;
    end_frame();
    impl_->in_offscreen_frame = false;
    impl_->offscreen_rt_target = kNullTextureHandle;
    return true;
}

bool SdlGpuRenderBackend::begin_render_target(TextureHandle target, bool clear_color,
                                              const Color& clear) {
    if (!impl_ || !impl_->in_frame || impl_->in_render_target) return false;
    auto it = impl_->textures.find(target);
    if (it == impl_->textures.end() || !it->second.is_rt || !it->second.tex) return false;

    Impl::RecordedPass pass{};
    pass.target_handle = target;
    pass.clear_color = clear_color;
    pass.clear = clear;
    pass.width = it->second.width;
    pass.height = it->second.height;
    pass.is_r8 = (it->second.format == SDL_GPU_TEXTUREFORMAT_R8_UNORM);
    impl_->frame_passes.push_back(std::move(pass));
    impl_->active_pass_index = impl_->frame_passes.size() - 1u;
    impl_->in_render_target = true;
    impl_->target_is_r8 = impl_->frame_passes.back().is_r8;
    impl_->target_w = it->second.width;
    impl_->target_h = it->second.height;
    impl_->scissor_empty = false;
    impl_->cur_pass_has_scissor = false;
    return true;
}

void SdlGpuRenderBackend::end_render_target() {
    if (!impl_ || !impl_->in_frame || !impl_->in_render_target) return;
    impl_->in_render_target = false;
    impl_->target_is_r8 = false;
    impl_->target_w = impl_->width;
    impl_->target_h = impl_->height;

    Impl::RecordedPass main_pass{};
    main_pass.target_handle = kNullTextureHandle;
    main_pass.clear_color = false; // LOAD existing main framebuffer
    main_pass.width = impl_->width;
    main_pass.height = impl_->height;
    main_pass.is_r8 = false;
    impl_->frame_passes.push_back(std::move(main_pass));
    impl_->active_pass_index = impl_->frame_passes.size() - 1u;
    impl_->update_scissor_state(impl_->has_custom_scissor ? &impl_->custom_scissor : nullptr);
}

void SdlGpuRenderBackend::set_scissor_rect(const Rect* rect) {
    if (!impl_ || !impl_->in_frame) return;
    if (!impl_->in_render_target) {
        if (rect) {
            impl_->has_custom_scissor = true;
            impl_->custom_scissor = *rect;
        } else {
            impl_->has_custom_scissor = false;
        }
    }
    impl_->update_scissor_state(rect);
}

void SdlGpuRenderBackend::draw_quad(const QuadDrawCmd& cmd) {
    if (!impl_ || !impl_->in_frame || impl_->scissor_empty) return;
    SDL_GPUTexture* tex = impl_->white_fallback;
    bool flip_v = false;
    if (cmd.texture != kNullTextureHandle) {
        if (auto it = impl_->textures.find(cmd.texture); it != impl_->textures.end()) {
            tex = it->second.tex;
            flip_v = it->second.origin_bottom_left;
        }
    }

    const float x0 = cmd.rect.x;
    const float y0 = cmd.rect.y;
    const float x1 = cmd.rect.x + cmd.rect.width;
    const float y1 = cmd.rect.y + cmd.rect.height;
    const float u0 = cmd.uv.x;
    float v0 = cmd.uv.y;
    const float u1 = cmd.uv.x + cmd.uv.width;
    float v1 = cmd.uv.y + cmd.uv.height;
    if (flip_v) {
        v0 = 1.0f - v0;
        v1 = 1.0f - v1;
    }

    float px[4]{x0, x1, x1, x0};
    float py[4]{y0, y0, y1, y1};
    if (std::fabs(cmd.rotation_rad) > 1e-6f) {
        const float cx = (x0 + x1) * 0.5f;
        const float cy = (y0 + y1) * 0.5f;
        const float cs = std::cos(cmd.rotation_rad);
        const float sn = std::sin(cmd.rotation_rad);
        for (int i = 0; i < 4; ++i) {
            const float dx = px[i] - cx;
            const float dy = py[i] - cy;
            px[i] = cx + dx * cs - dy * sn;
            py[i] = cy + dx * sn + dy * cs;
        }
    }

    const int32_t vbase = static_cast<int32_t>(impl_->frame_verts.size());
    const uint32_t ibase = static_cast<uint32_t>(impl_->frame_indices.size());
    impl_->frame_verts.push_back(Vertex2D{px[0], py[0], u0, v0, cmd.tint});
    impl_->frame_verts.push_back(Vertex2D{px[1], py[1], u1, v0, cmd.tint});
    impl_->frame_verts.push_back(Vertex2D{px[2], py[2], u1, v1, cmd.tint});
    impl_->frame_verts.push_back(Vertex2D{px[3], py[3], u0, v1, cmd.tint});
    impl_->frame_indices.push_back(0u);
    impl_->frame_indices.push_back(1u);
    impl_->frame_indices.push_back(2u);
    impl_->frame_indices.push_back(0u);
    impl_->frame_indices.push_back(2u);
    impl_->frame_indices.push_back(3u);

    Impl::RecordedDraw d{};
    d.kind = impl_->target_is_r8 ? Impl::DrawKind::MaskR8 : Impl::DrawKind::Straight;
    d.blend = BlendMode::Alpha;
    d.tex = tex;
    d.mask_tex = impl_->white_fallback;
    d.first_index = ibase;
    d.index_count = 6u;
    d.vertex_offset = vbase;
    d.has_scissor = impl_->cur_pass_has_scissor;
    d.scissor = impl_->cur_pass_scissor;
    impl_->frame_passes[impl_->active_pass_index].draws.push_back(d);
}

void SdlGpuRenderBackend::draw_indexed_triangles(TextureHandle texture,
                                                 std::span<const Vertex2D> vertices,
                                                 std::span<const uint32_t> indices,
                                                 BlendMode blend) {
    Draw2DOptions opts{};
    opts.blend = blend;
    draw_indexed_triangles_ex(texture, vertices, indices, opts);
}

void SdlGpuRenderBackend::draw_indexed_triangles_ex(TextureHandle texture,
                                                    std::span<const Vertex2D> vertices,
                                                    std::span<const uint32_t> indices,
                                                    const Draw2DOptions& opts) {
    if (!impl_ || !impl_->in_frame || impl_->scissor_empty || vertices.empty() ||
        indices.size() < 3u) {
        return;
    }
    const size_t tri_indices = (indices.size() / 3u) * 3u;
    const size_t vcount = vertices.size();
    for (size_t i = 0; i < tri_indices; ++i) {
        if (indices[i] >= vcount) return;
    }
    SDL_GPUTexture* tex = impl_->white_fallback;
    float src_w = 1.0f;
    float src_h = 1.0f;
    bool flip_v = false;
    if (texture != kNullTextureHandle) {
        if (auto it = impl_->textures.find(texture); it != impl_->textures.end()) {
            tex = it->second.tex;
            src_w = static_cast<float>(std::max<uint32_t>(1u, it->second.width));
            src_h = static_cast<float>(std::max<uint32_t>(1u, it->second.height));
            flip_v = it->second.origin_bottom_left;
        }
    }
    SDL_GPUTexture* mask_tex = impl_->white_fallback;
    bool has_mask = false;
    if (opts.mask_texture != kNullTextureHandle) {
        if (auto mit = impl_->textures.find(opts.mask_texture); mit != impl_->textures.end()) {
            mask_tex = mit->second.tex;
            has_mask = true;
        }
    }

    const int32_t vbase = static_cast<int32_t>(impl_->frame_verts.size());
    const uint32_t ibase = static_cast<uint32_t>(impl_->frame_indices.size());
    impl_->frame_verts.insert(impl_->frame_verts.end(), vertices.begin(), vertices.end());
    if (flip_v) {
        for (size_t i = static_cast<size_t>(vbase); i < impl_->frame_verts.size(); ++i) {
            impl_->frame_verts[i].v = 1.0f - impl_->frame_verts[i].v;
        }
    }
    impl_->frame_indices.insert(impl_->frame_indices.end(), indices.begin(),
                                indices.begin() + static_cast<ptrdiff_t>(tri_indices));

    Impl::RecordedDraw d{};
    d.kind = impl_->target_is_r8 ? Impl::DrawKind::MaskR8 : Impl::DrawKind::Ex;
    d.blend = opts.blend;
    d.tex = tex;
    d.mask_tex = mask_tex;
    d.first_index = ibase;
    d.index_count = static_cast<uint32_t>(tri_indices);
    d.vertex_offset = vbase;
    d.uniforms.mc[0] = opts.multiply_color.r;
    d.uniforms.mc[1] = opts.multiply_color.g;
    d.uniforms.mc[2] = opts.multiply_color.b;
    d.uniforms.mc[3] = opts.multiply_color.a;
    d.uniforms.sc[0] = opts.screen_color.r;
    d.uniforms.sc[1] = opts.screen_color.g;
    d.uniforms.sc[2] = opts.screen_color.b;
    d.uniforms.sc[3] = opts.screen_color.a;
    d.uniforms.vp[0] = static_cast<float>(impl_->target_w);
    d.uniforms.vp[1] = static_cast<float>(impl_->target_h);
    d.uniforms.flags =
        (has_mask ? 1 : 0) | (opts.invert_mask ? 2 : 0) | (opts.premultiplied_texture ? 4 : 0);
    if (opts.blur_radius_px > 0.05f) {
        const float r = std::clamp(opts.blur_radius_px, 0.05f, 128.0f);
        if (opts.blur_axis == 0u) {
            d.uniforms.flags |= 8;
            d.uniforms.blur[0] = (r / 6.0f) / src_w;
            d.uniforms.blur[1] = 0.0f;
            d.uniforms.blur[2] = r;
        } else if (opts.blur_axis == 1u) {
            d.uniforms.flags |= 8;
            d.uniforms.blur[0] = 0.0f;
            d.uniforms.blur[1] = (r / 6.0f) / src_h;
            d.uniforms.blur[2] = r;
        } else {
            d.uniforms.flags |= 16;
            d.uniforms.blur[0] = r / src_w;
            d.uniforms.blur[1] = r / src_h;
            d.uniforms.blur[2] = r;
        }
    }
    d.has_scissor = impl_->cur_pass_has_scissor;
    d.scissor = impl_->cur_pass_scissor;
    d.repeat_texture = opts.repeat_texture;
    impl_->frame_passes[impl_->active_pass_index].draws.push_back(d);
}

void SdlGpuRenderBackend::end_frame() {
    if (!impl_ || !impl_->device || !impl_->in_frame) return;
    impl_->in_frame = false;

    SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(impl_->device);
    if (!cmd) {
        impl_->flush_deferred_destroys();
        return;
    }

    const bool is_offscreen = impl_->in_offscreen_frame;
    const bool is_offscreen_rt = is_offscreen && (impl_->offscreen_rt_target != kNullTextureHandle);
    SDL_GPUTexture* swap_tex = nullptr;
    Uint32 sw_w = is_offscreen ? (is_offscreen_rt ? impl_->target_w : impl_->offscreen_target_w)
                               : impl_->width;
    Uint32 sw_h = is_offscreen ? (is_offscreen_rt ? impl_->target_h : impl_->offscreen_target_h)
                               : impl_->height;
    if (!is_offscreen && impl_->window) {
        if (!SDL_WaitAndAcquireGPUSwapchainTexture(cmd, impl_->window, &swap_tex, &sw_w, &sw_h)) {
            (void)SDL_CancelGPUCommandBuffer(cmd);
            impl_->flush_deferred_destroys();
            return;
        }
        if (!swap_tex || sw_w == 0u || sw_h == 0u) {
            (void)SDL_SubmitGPUCommandBuffer(cmd);
            impl_->flush_deferred_destroys();
            return;
        }
    }

    // Always render main passes into an RGBA8 offscreen target so on-demand ReadPixels /
    // capture_last_frame_rgba8() returns real pixels even while presenting to a window.
    const bool use_offscreen_main = true;
    SDL_GPUTexture* main_tex = is_offscreen ? impl_->offscreen_target : swap_tex;
    SDL_GPUTextureFormat main_fmt = impl_->swapchain_format;
    uint32_t main_w = sw_w;
    uint32_t main_h = sw_h;
    if (is_offscreen_rt) {
        auto rt_it = impl_->textures.find(impl_->offscreen_rt_target);
        if (rt_it == impl_->textures.end() || !rt_it->second.tex) {
            (void)SDL_CancelGPUCommandBuffer(cmd);
            impl_->flush_deferred_destroys();
            return;
        }
        main_tex = rt_it->second.tex;
        main_fmt = rt_it->second.format;
        main_w = rt_it->second.width;
        main_h = rt_it->second.height;
    } else if (is_offscreen) {
        if (!main_tex || main_w == 0u || main_h == 0u) {
            (void)SDL_CancelGPUCommandBuffer(cmd);
            impl_->flush_deferred_destroys();
            return;
        }
        main_fmt = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
    } else if (use_offscreen_main) {
        if (!impl_->ensure_color_target(sw_w, sw_h)) {
            (void)SDL_CancelGPUCommandBuffer(cmd);
            impl_->flush_deferred_destroys();
            return;
        }
        main_tex = impl_->color_target;
        main_fmt = SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM;
        main_w = impl_->color_target_w;
        main_h = impl_->color_target_h;
    }
    const bool main_is_bgra = (main_fmt == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);

    const size_t vbytes = impl_->frame_verts.size() * sizeof(Vertex2D);
    const size_t ibytes = impl_->frame_indices.size() * sizeof(uint32_t);
    if (vbytes > 0u && ibytes > 0u) {
        if (!impl_->ensure_dynamic_buffers(vbytes, ibytes)) {
            (void)SDL_CancelGPUCommandBuffer(cmd);
            impl_->flush_deferred_destroys();
            return;
        }
        void* vmap = SDL_MapGPUTransferBuffer(impl_->device, impl_->vtx_upload, true);
        void* imap = SDL_MapGPUTransferBuffer(impl_->device, impl_->idx_upload, true);
        if (!vmap || !imap) {
            if (vmap) SDL_UnmapGPUTransferBuffer(impl_->device, impl_->vtx_upload);
            if (imap) SDL_UnmapGPUTransferBuffer(impl_->device, impl_->idx_upload);
            (void)SDL_CancelGPUCommandBuffer(cmd);
            impl_->flush_deferred_destroys();
            return;
        }
        std::memcpy(vmap, impl_->frame_verts.data(), vbytes);
        std::memcpy(imap, impl_->frame_indices.data(), ibytes);
        SDL_UnmapGPUTransferBuffer(impl_->device, impl_->vtx_upload);
        SDL_UnmapGPUTransferBuffer(impl_->device, impl_->idx_upload);

        SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd);
        if (!cp) {
            (void)SDL_CancelGPUCommandBuffer(cmd);
            impl_->flush_deferred_destroys();
            return;
        }
        SDL_GPUTransferBufferLocation vsrc{impl_->vtx_upload, 0u};
        SDL_GPUBufferRegion vdst{impl_->vtx_buf, 0u, static_cast<Uint32>(vbytes)};
        SDL_UploadToGPUBuffer(cp, &vsrc, &vdst, true);
        SDL_GPUTransferBufferLocation isrc{impl_->idx_upload, 0u};
        SDL_GPUBufferRegion idst{impl_->idx_buf, 0u, static_cast<Uint32>(ibytes)};
        SDL_UploadToGPUBuffer(cp, &isrc, &idst, true);
        SDL_EndGPUCopyPass(cp);
    }

    for (const auto& pass : impl_->frame_passes) {
        SDL_GPUTexture* target = main_tex;
        uint32_t pw = main_w;
        uint32_t ph = main_h;
        bool pass_is_bgra = main_is_bgra;
        bool pass_is_r8 = false;
        if (pass.target_handle != kNullTextureHandle) {
            auto it = impl_->textures.find(pass.target_handle);
            if (it == impl_->textures.end() || !it->second.tex) continue;
            target = it->second.tex;
            pw = it->second.width;
            ph = it->second.height;
            pass_is_r8 = (it->second.format == SDL_GPU_TEXTUREFORMAT_R8_UNORM);
            pass_is_bgra = (it->second.format == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
        }

        SDL_GPUColorTargetInfo cti{};
        cti.texture = target;
        cti.load_op = pass.clear_color ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        cti.store_op = SDL_GPU_STOREOP_STORE;
        cti.clear_color = SDL_FColor{pass.clear.r, pass.clear.g, pass.clear.b, pass.clear.a};

        SDL_GPURenderPass* rp = SDL_BeginGPURenderPass(cmd, &cti, 1u, nullptr);
        if (!rp) continue;

        if (!pass.draws.empty() && impl_->vtx_buf && impl_->idx_buf) {
            SDL_GPUBufferBinding vb{impl_->vtx_buf, 0u};
            SDL_BindGPUVertexBuffers(rp, 0u, &vb, 1u);
            SDL_GPUBufferBinding ib{impl_->idx_buf, 0u};
            SDL_BindGPUIndexBuffer(rp, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);

            VsUniformsCpu vu{};
            vu.viewport[0] =
                static_cast<float>(pass.target_handle == kNullTextureHandle
                                       ? (is_offscreen ? main_w : impl_->width)
                                       : pw);
            vu.viewport[1] =
                static_cast<float>(pass.target_handle == kNullTextureHandle
                                       ? (is_offscreen ? main_h : impl_->height)
                                       : ph);
            SDL_PushGPUVertexUniformData(cmd, 0u, &vu, sizeof(vu));

            SDL_GPUGraphicsPipeline* active_pso = nullptr;
            const SDL_Rect full_rect{0, 0, static_cast<int>(pw), static_cast<int>(ph)};
            bool last_had_custom_scissor = false;

            for (const auto& d : pass.draws) {
                SDL_GPUGraphicsPipeline* pso = nullptr;
                const int bi = std::clamp(static_cast<int>(d.blend), 0, 3);
                if (pass_is_r8 || d.kind == Impl::DrawKind::MaskR8) {
                    pso = impl_->pso_mask_r8;
                } else if (d.kind == Impl::DrawKind::Ex) {
                    pso = pass_is_bgra ? impl_->pso_ex_bgra[bi] : impl_->pso_ex_rgba[bi];
                } else {
                    pso = pass_is_bgra ? impl_->pso_straight_bgra[bi] : impl_->pso_straight_rgba[bi];
                }
                if (!pso) continue;
                if (pso != active_pso) {
                    SDL_BindGPUGraphicsPipeline(rp, pso);
                    active_pso = pso;
                }
                if (d.has_scissor) {
                    SDL_SetGPUScissor(rp, &d.scissor);
                    last_had_custom_scissor = true;
                } else if (last_had_custom_scissor) {
                    SDL_SetGPUScissor(rp, &full_rect);
                    last_had_custom_scissor = false;
                }

                SDL_GPUSampler* main_samp =
                    (d.repeat_texture && impl_->sampler_repeat) ? impl_->sampler_repeat
                                                                : impl_->sampler;
                if (d.kind == Impl::DrawKind::Ex || d.kind == Impl::DrawKind::MaskR8 || pass_is_r8) {
                    SDL_GPUTextureSamplerBinding bindings[2]{
                        {d.tex ? d.tex : impl_->white_fallback, main_samp},
                        {d.mask_tex ? d.mask_tex : impl_->white_fallback, impl_->sampler},
                    };
                    SDL_BindGPUFragmentSamplers(rp, 0u, bindings, 2u);
                    DrawUniformsCpu u = d.uniforms;
                    u.vp[0] = static_cast<float>(pw);
                    u.vp[1] = static_cast<float>(ph);
                    SDL_PushGPUFragmentUniformData(cmd, 0u, &u, sizeof(u));
                } else {
                    SDL_GPUTextureSamplerBinding binding{
                        d.tex ? d.tex : impl_->white_fallback, main_samp};
                    SDL_BindGPUFragmentSamplers(rp, 0u, &binding, 1u);
                }
                SDL_DrawGPUIndexedPrimitives(rp, d.index_count, 1u, d.first_index, d.vertex_offset,
                                             0u);
            }
        }
        SDL_EndGPURenderPass(rp);
    }

    if (!is_offscreen && use_offscreen_main && impl_->color_target) {
        impl_->color_target_valid = true;
        if (impl_->window && swap_tex) {
            SDL_GPUBlitInfo blit{};
            blit.source.texture = impl_->color_target;
            blit.source.w = main_w;
            blit.source.h = main_h;
            blit.destination.texture = swap_tex;
            blit.destination.w = sw_w;
            blit.destination.h = sw_h;
            blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
            blit.filter = SDL_GPU_FILTER_LINEAR;
            SDL_BlitGPUTexture(cmd, &blit);
        }
    }

    SDL_GPUTexture* readback_tex = is_offscreen ? impl_->offscreen_target : impl_->color_target;
    const bool want_readback =
        (is_offscreen && impl_->offscreen_readback_out && readback_tex) ||
        (!is_offscreen && impl_->capturing_frame && readback_tex);
    if (want_readback) {
        const size_t nbytes = static_cast<size_t>(main_w) * static_cast<size_t>(main_h) * 4u;
        if (impl_->ensure_download_buffer(nbytes)) {
            SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd);
            if (cp) {
                SDL_GPUTextureRegion src{};
                src.texture = readback_tex;
                src.w = main_w;
                src.h = main_h;
                src.d = 1;
                SDL_GPUTextureTransferInfo dst{};
                dst.transfer_buffer = impl_->download_buf;
                dst.offset = 0;
                dst.pixels_per_row = main_w;
                dst.rows_per_layer = main_h;
                SDL_DownloadFromGPUTexture(cp, &src, &dst);
                SDL_EndGPUCopyPass(cp);
            }
            SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd);
            if (fence) {
                (void)SDL_WaitForGPUFences(impl_->device, true, &fence, 1u);
                SDL_ReleaseGPUFence(impl_->device, fence);
                void* mapped = SDL_MapGPUTransferBuffer(impl_->device, impl_->download_buf, false);
                if (mapped) {
                    if (is_offscreen && impl_->offscreen_readback_out) {
                        impl_->offscreen_readback_out->resize(nbytes);
                        std::memcpy(impl_->offscreen_readback_out->data(), mapped, nbytes);
                    } else {
                        impl_->last_capture_rgba.resize(nbytes);
                        std::memcpy(impl_->last_capture_rgba.data(), mapped, nbytes);
                        impl_->last_capture_w = main_w;
                        impl_->last_capture_h = main_h;
                    }
                    SDL_UnmapGPUTransferBuffer(impl_->device, impl_->download_buf);
                }
            }
        } else {
            (void)SDL_SubmitGPUCommandBuffer(cmd);
        }
    } else {
        (void)SDL_SubmitGPUCommandBuffer(cmd);
    }

    if (!is_offscreen) ++impl_->presented_frames;
    if (!impl_->tex_upload_used_this_frame && impl_->tex_upload) {
        impl_->release_tex_upload_buffer();
    }
    impl_->tex_upload_used_this_frame = false;
    impl_->flush_deferred_destroys();
}

Result<std::vector<uint8_t>> SdlGpuRenderBackend::readback_rgba8() {
    if (!impl_ || !impl_->device) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::InternalError,
                                                  "SdlGpuRenderBackend not initialized");
    }
    if (impl_->last_capture_rgba.empty() || impl_->last_capture_w == 0u ||
        impl_->last_capture_h == 0u) {
        return Result<std::vector<uint8_t>>::fail(
            ErrorCode::InvalidArgument,
            "No captured frame available; call request_frame_capture() before begin_frame()");
    }
    return Result<std::vector<uint8_t>>::ok(impl_->last_capture_rgba);
}

bool SdlGpuRenderBackend::capture_last_frame_rgba8(uint32_t& out_w, uint32_t& out_h,
                                                   std::vector<uint8_t>& out_rgba) {
    if (!impl_ || !impl_->device) return false;
    if (!impl_->in_frame && impl_->color_target && impl_->color_target_valid &&
        impl_->color_target_w > 0u && impl_->color_target_h > 0u) {
        const size_t nbytes =
            static_cast<size_t>(impl_->color_target_w) * static_cast<size_t>(impl_->color_target_h) *
            4u;
        if (impl_->ensure_download_buffer(nbytes)) {
            if (SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(impl_->device)) {
                if (SDL_GPUCopyPass* cp = SDL_BeginGPUCopyPass(cmd)) {
                    SDL_GPUTextureRegion src{};
                    src.texture = impl_->color_target;
                    src.w = impl_->color_target_w;
                    src.h = impl_->color_target_h;
                    src.d = 1;
                    SDL_GPUTextureTransferInfo dst{};
                    dst.transfer_buffer = impl_->download_buf;
                    dst.offset = 0;
                    dst.pixels_per_row = impl_->color_target_w;
                    dst.rows_per_layer = impl_->color_target_h;
                    SDL_DownloadFromGPUTexture(cp, &src, &dst);
                    SDL_EndGPUCopyPass(cp);
                }
                if (SDL_GPUFence* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(cmd)) {
                    (void)SDL_WaitForGPUFences(impl_->device, true, &fence, 1u);
                    SDL_ReleaseGPUFence(impl_->device, fence);
                    if (void* mapped =
                            SDL_MapGPUTransferBuffer(impl_->device, impl_->download_buf, false)) {
                        out_rgba.resize(nbytes);
                        std::memcpy(out_rgba.data(), mapped, nbytes);
                        out_w = impl_->color_target_w;
                        out_h = impl_->color_target_h;
                        SDL_UnmapGPUTransferBuffer(impl_->device, impl_->download_buf);
                        return true;
                    }
                }
            }
        }
    }
    if (!impl_->last_capture_rgba.empty() && impl_->last_capture_w > 0u &&
        impl_->last_capture_h > 0u) {
        out_w = impl_->last_capture_w;
        out_h = impl_->last_capture_h;
        out_rgba = impl_->last_capture_rgba;
        return true;
    }
    return false;
}

void SdlGpuRenderBackend::shutdown() {
    if (!impl_) return;
    if (impl_->device) {
        (void)SDL_WaitForGPUIdle(impl_->device);
        impl_->flush_deferred_destroys();
        for (auto& [h, e] : impl_->textures) {
            (void)h;
            if (e.tex) SDL_ReleaseGPUTexture(impl_->device, e.tex);
        }
        impl_->textures.clear();
        if (impl_->color_target) {
            SDL_ReleaseGPUTexture(impl_->device, impl_->color_target);
            impl_->color_target = nullptr;
        }
        if (impl_->offscreen_target) {
            SDL_ReleaseGPUTexture(impl_->device, impl_->offscreen_target);
            impl_->offscreen_target = nullptr;
        }
        impl_->color_target_valid = false;
        if (impl_->white_fallback) {
            SDL_ReleaseGPUTexture(impl_->device, impl_->white_fallback);
            impl_->white_fallback = nullptr;
        }
        if (impl_->sampler) {
            SDL_ReleaseGPUSampler(impl_->device, impl_->sampler);
            impl_->sampler = nullptr;
        }
        if (impl_->sampler_repeat) {
            SDL_ReleaseGPUSampler(impl_->device, impl_->sampler_repeat);
            impl_->sampler_repeat = nullptr;
        }
        if (impl_->vtx_buf) {
            SDL_ReleaseGPUBuffer(impl_->device, impl_->vtx_buf);
            impl_->vtx_buf = nullptr;
        }
        if (impl_->idx_buf) {
            SDL_ReleaseGPUBuffer(impl_->device, impl_->idx_buf);
            impl_->idx_buf = nullptr;
        }
        if (impl_->vtx_upload) {
            SDL_ReleaseGPUTransferBuffer(impl_->device, impl_->vtx_upload);
            impl_->vtx_upload = nullptr;
        }
        if (impl_->idx_upload) {
            SDL_ReleaseGPUTransferBuffer(impl_->device, impl_->idx_upload);
            impl_->idx_upload = nullptr;
        }
        impl_->release_tex_upload_buffer();
        if (impl_->download_buf) {
            SDL_ReleaseGPUTransferBuffer(impl_->device, impl_->download_buf);
            impl_->download_buf = nullptr;
        }
        for (int i = 0; i < 4; ++i) {
            if (impl_->pso_straight_rgba[i]) SDL_ReleaseGPUGraphicsPipeline(impl_->device, impl_->pso_straight_rgba[i]);
            if (impl_->pso_straight_bgra[i]) SDL_ReleaseGPUGraphicsPipeline(impl_->device, impl_->pso_straight_bgra[i]);
            if (impl_->pso_ex_rgba[i]) SDL_ReleaseGPUGraphicsPipeline(impl_->device, impl_->pso_ex_rgba[i]);
            if (impl_->pso_ex_bgra[i]) SDL_ReleaseGPUGraphicsPipeline(impl_->device, impl_->pso_ex_bgra[i]);
            impl_->pso_straight_rgba[i] = nullptr;
            impl_->pso_straight_bgra[i] = nullptr;
            impl_->pso_ex_rgba[i] = nullptr;
            impl_->pso_ex_bgra[i] = nullptr;
        }
        if (impl_->pso_mask_r8) {
            SDL_ReleaseGPUGraphicsPipeline(impl_->device, impl_->pso_mask_r8);
            impl_->pso_mask_r8 = nullptr;
        }
        if (impl_->vs_quad) {
            SDL_ReleaseGPUShader(impl_->device, impl_->vs_quad);
            impl_->vs_quad = nullptr;
        }
        if (impl_->fs_quad) {
            SDL_ReleaseGPUShader(impl_->device, impl_->fs_quad);
            impl_->fs_quad = nullptr;
        }
        if (impl_->fs_quad_ex) {
            SDL_ReleaseGPUShader(impl_->device, impl_->fs_quad_ex);
            impl_->fs_quad_ex = nullptr;
        }
        if (impl_->fs_mask) {
            SDL_ReleaseGPUShader(impl_->device, impl_->fs_mask);
            impl_->fs_mask = nullptr;
        }
        if (impl_->window) {
            SDL_ReleaseWindowFromGPUDevice(impl_->device, impl_->window);
            impl_->window = nullptr;
        }
        SDL_DestroyGPUDevice(impl_->device);
        impl_->device = nullptr;
    }
    impl_->bc1_supported = false;
    impl_->bc3_supported = false;
    impl_->bc7_supported = false;
    impl_->in_frame = false;
    impl_->in_render_target = false;
    impl_->vtx_cap_bytes = 0;
    impl_->vtx_upload_cap = 0;
    impl_->idx_cap_bytes = 0;
    impl_->idx_upload_cap = 0;
    impl_->download_cap_bytes = 0;
}

} // namespace proscenia
