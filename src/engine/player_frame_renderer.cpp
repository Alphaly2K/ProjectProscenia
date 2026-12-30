#include "proscenia/engine/player_frame_renderer.hpp"

#include "bridge/bridge_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>

#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/core/log.hpp"
#include "proscenia/core/memory.hpp"
#include "proscenia/engine/tmp_sdf_font.hpp"
#include "proscenia/engine/ui_layout.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"

namespace proscenia {

namespace bridge_detail {
bool is_runtime_texture_non_readable(const UnityObjectBridge* bridge, int32_t instance_id,
                                     uint32_t tex_gen);
void clear_runtime_texture_non_readable(const UnityObjectBridge* bridge, int32_t instance_id);
} // namespace bridge_detail

namespace {

bool release_runtime_rgba_if_non_readable(const UnityObjectBridge& bridge,
                                          NativeAssetObject* tex_nat) {
    if (!tex_nat || tex_nat->class_id != 28 || tex_nat->runtime_rgba.empty()) return false;
    if (!bridge_detail::is_runtime_texture_non_readable(&bridge, tex_nat->instance_id,
                                                        tex_nat->runtime_tex_gen)) {
        return false;
    }
    const size_t freed = tex_nat->runtime_rgba.capacity();
    std::vector<uint8_t>().swap(tex_nat->runtime_rgba);
    bridge_detail::clear_runtime_texture_non_readable(&bridge, tex_nat->instance_id);
    static size_t s_pending_relief_bytes = 0u;
    s_pending_relief_bytes += freed;
    if (freed >= 4u * 1024u * 1024u || s_pending_relief_bytes >= 16u * 1024u * 1024u) {
        s_pending_relief_bytes = 0u;
        release_allocator_memory();
    }
    return true;
}

std::optional<CompressedTextureFormat> unity_format_to_compressed(int32_t fmt) noexcept {
    switch (fmt) {
        case 10:
        case 28: return CompressedTextureFormat::BC1_RGBA;
        case 12:
        case 29: return CompressedTextureFormat::BC3_RGBA;
        case 25: return CompressedTextureFormat::BC7_RGBA;
        default: return std::nullopt;
    }
}

const char* compressed_format_label(CompressedTextureFormat fmt) noexcept {
    switch (fmt) {
        case CompressedTextureFormat::BC1_RGBA: return "BC1";
        case CompressedTextureFormat::BC3_RGBA: return "BC3";
        case CompressedTextureFormat::BC7_RGBA: return "BC7";
    }
    return "BCn";
}

constexpr Color kDefaultToneDimRgb{0.86f, 0.85f, 0.90f, 1.0f};

} // namespace

Color compute_tone_lut_tint_from_rgba(std::span<const uint8_t> rgba, uint32_t w,
                                      uint32_t h) noexcept {
    if (w == 0u || h == 0u || rgba.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
        return kDefaultToneDimRgb;
    }
    auto sample_u = [&](float u) noexcept -> Color {
        const float fx = std::clamp(u, 0.0f, 1.0f) * static_cast<float>(w - 1u);
        const uint32_t x = static_cast<uint32_t>(std::round(fx));
        const uint32_t y = h / 2u;
        const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + x) * 4u;
        return Color{static_cast<float>(rgba[idx + 0u]) / 255.0f,
                     static_cast<float>(rgba[idx + 1u]) / 255.0f,
                     static_cast<float>(rgba[idx + 2u]) / 255.0f, 1.0f};
    };
    const Color c0 = sample_u(0.02f);
    const Color c1 = sample_u(0.98f);
    const float l0 = 0.299f * c0.r + 0.587f * c0.g + 0.114f * c0.b;
    const float l1 = 0.299f * c1.r + 0.587f * c1.g + 0.114f * c1.b;
    // Detect 1D/2D tone-curve LUT (input u -> mapped RGB) vs uniform swatch tint texture.
    if (w >= 4u && l1 > l0 + 0.15f && l0 < 0.35f) {
        float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f, sum_u = 0.0f;
        constexpr int kSamples = 14;
        for (int i = 0; i < kSamples; ++i) {
            const float u =
                0.25f + (0.65f * static_cast<float>(i)) / static_cast<float>(kSamples - 1);
            const Color c = sample_u(u);
            sum_r += c.r;
            sum_g += c.g;
            sum_b += c.b;
            sum_u += u;
        }
        const float inv = (sum_u > 1e-4f) ? (1.0f / sum_u) : 1.0f;
        return Color{std::clamp(sum_r * inv, 0.0f, 1.5f), std::clamp(sum_g * inv, 0.0f, 1.5f),
                     std::clamp(sum_b * inv, 0.0f, 1.5f), 1.0f};
    }
    double sr = 0.0, sg = 0.0, sb = 0.0;
    const uint32_t step_x = std::max<uint32_t>(1u, w / 32u);
    const uint32_t step_y = std::max<uint32_t>(1u, h / 32u);
    uint64_t count = 0u;
    for (uint32_t y = 0; y < h; y += step_y) {
        for (uint32_t x = 0; x < w; x += step_x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + x) * 4u;
            sr += static_cast<double>(rgba[idx + 0u]) / 255.0;
            sg += static_cast<double>(rgba[idx + 1u]) / 255.0;
            sb += static_cast<double>(rgba[idx + 2u]) / 255.0;
            ++count;
        }
    }
    if (count == 0u) return kDefaultToneDimRgb;
    return Color{static_cast<float>(sr / static_cast<double>(count)),
                 static_cast<float>(sg / static_cast<double>(count)),
                 static_cast<float>(sb / static_cast<double>(count)), 1.0f};
}

Color apply_tone_intensity(const Color& base, float tone_intensity,
                           const Color& tone_rgb) noexcept {
    const float t = std::clamp(tone_intensity, 0.0f, 1.0f);
    if (t <= 1e-4f) return base;
    const float om = 1.0f - t;
    return Color{std::clamp(base.r * (om + t * tone_rgb.r), 0.0f, 1.0f),
                 std::clamp(base.g * (om + t * tone_rgb.g), 0.0f, 1.0f),
                 std::clamp(base.b * (om + t * tone_rgb.b), 0.0f, 1.0f), base.a};
}

Color evaluate_persp_lit_shading(const Vec3& world_pos, const Vec3& world_normal,
                                 uint32_t layer_bit, const std::vector<SceneLightInfo>& lights,
                                 const Color& emission) noexcept {
    bool any_matching = false;
    for (const auto& l : lights) {
        if ((static_cast<uint32_t>(l.culling_mask) & layer_bit) != 0u && l.intensity > 1e-4f) {
            any_matching = true;
            break;
        }
    }
    if (!any_matching) return Color{1.0f, 1.0f, 1.0f, 1.0f};

    // Subtle URP-style hemispheric ambient so lit 3D walls/stained glass stay luminous (~0.95-1.0)
    // under active lights while shadowed/lower recesses keep natural atmospheric depth (~0.80-0.88).
    const float hemi = std::clamp(world_normal.y * 0.5f + 0.5f, 0.0f, 1.0f);
    float acc_r = 0.75f + 0.11f * hemi + emission.r;
    float acc_g = 0.73f + 0.11f * hemi + emission.g;
    float acc_b = 0.75f + 0.11f * hemi + emission.b;

    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    for (const auto& l : lights) {
        if ((static_cast<uint32_t>(l.culling_mask) & layer_bit) == 0u || l.intensity <= 1e-4f) {
            continue;
        }
        const float eff_int = std::min(l.intensity, 4.0f);
        if (l.type == 1) {
            // Directional light shines along +direction; vector toward light is -direction.
            const float lx = -l.direction.x;
            const float ly = -l.direction.y;
            const float lz = -l.direction.z;
            const float ndl =
                std::max(0.0f, world_normal.x * lx + world_normal.y * ly + world_normal.z * lz);
            const float wrap = 0.25f + 0.75f * ndl;
            const float gain = 0.42f * eff_int * wrap;
            acc_r += l.color.r * gain;
            acc_g += l.color.g * gain;
            acc_b += l.color.b * gain;
        } else {
            // Spot (0) or Point (2) light.
            const float dx = l.position.x - world_pos.x;
            const float dy = l.position.y - world_pos.y;
            const float dz = l.position.z - world_pos.z;
            const float dist2 = dx * dx + dy * dy + dz * dz;
            const float dist = std::sqrt(std::max(dist2, 1e-6f));
            const float inv_d = 1.0f / dist;
            const float lx = dx * inv_d;
            const float ly = dy * inv_d;
            const float lz = dz * inv_d;
            const float ndl =
                std::max(0.0f, world_normal.x * lx + world_normal.y * ly + world_normal.z * lz);
            const float range = std::max(l.range, 1.0f);
            // Smooth distance falloff so room-scale overhead lights illuminate walls/stands
            // while still preserving a clear center-to-corner and upper-to-lower gradient.
            const float norm_d = dist / std::max(range, 28.0f);
            float att = 1.0f / (1.0f + norm_d * norm_d);
            if (l.range < 10.0f - 1e-3f) {
                // Honor explicit tight ranges (<10) set by scripts or tests.
                const float tight_d = dist / range;
                att = 1.0f / (1.0f + tight_d * tight_d);
            }
            if (l.type == 0) {
                const float cos_theta = -(lx * l.direction.x + ly * l.direction.y + lz * l.direction.z);
                const float cos_outer =
                    std::cos(std::clamp(l.spot_angle_deg, 2.0f, 178.0f) * 0.5f * kDegToRad);
                const float cos_inner =
                    std::cos(std::clamp(l.inner_spot_angle_deg, 1.0f, l.spot_angle_deg) * 0.5f *
                             kDegToRad);
                const float denom = std::max(1e-4f, cos_inner - cos_outer);
                const float spot_t = std::clamp((cos_theta - cos_outer) / denom, 0.0f, 1.0f);
                const float spot_smooth = spot_t * spot_t * (3.0f - 2.0f * spot_t);
                att *= (0.20f + 0.80f * spot_smooth);
            }
            const float wrap = 0.30f + 0.70f * ndl;
            const float gain = 0.48f * eff_int * att * wrap;
            acc_r += l.color.r * gain;
            acc_g += l.color.g * gain;
            acc_b += l.color.b * gain;
        }
    }
    return Color{std::clamp(acc_r, 0.0f, 1.0f), std::clamp(acc_g, 0.0f, 1.0f),
                 std::clamp(acc_b, 0.0f, 1.0f), 1.0f};
}

uint32_t compute_persp_subdiv_steps(double max_edge_len) noexcept {
    if (!std::isfinite(max_edge_len) || max_edge_len <= 3.5) return 1u;
    const double raw = std::ceil(max_edge_len / 3.0);
    return static_cast<uint32_t>(std::clamp(raw, 2.0, 24.0));
}

void compute_supersampled_rt_size(int32_t logical_w, int32_t logical_h, uint32_t screen_rt_w,
                                  uint32_t screen_rt_h, uint32_t max_rt_dim, uint32_t& out_w,
                                  uint32_t& out_h) noexcept {
    const uint32_t cap = std::max<uint32_t>(1u, max_rt_dim);
    const uint32_t base_w =
        static_cast<uint32_t>(std::clamp<int32_t>(logical_w, 1, static_cast<int32_t>(cap)));
    const uint32_t base_h =
        static_cast<uint32_t>(std::clamp<int32_t>(logical_h, 1, static_cast<int32_t>(cap)));
    out_w = base_w;
    out_h = base_h;
    if (base_w < 640u || base_h < 360u || screen_rt_w <= base_w || screen_rt_h <= base_h) {
        return;
    }
    const float rt_aspect = static_cast<float>(base_w) / static_cast<float>(base_h);
    const float scr_aspect = static_cast<float>(screen_rt_w) / static_cast<float>(screen_rt_h);
    const float aspect_ratio =
        std::max(rt_aspect, scr_aspect) / std::max(0.01f, std::min(rt_aspect, scr_aspect));
    if (aspect_ratio > 1.06f) return;
    const float sx = static_cast<float>(screen_rt_w) / static_cast<float>(base_w);
    const float sy = static_cast<float>(screen_rt_h) / static_cast<float>(base_h);
    const float scale = std::clamp(std::min(sx, sy), 1.0f, 2.0f);
    out_w = std::clamp<uint32_t>(static_cast<uint32_t>(std::round(static_cast<float>(base_w) * scale)),
                                 base_w, cap);
    out_h = std::clamp<uint32_t>(static_cast<uint32_t>(std::round(static_cast<float>(base_h) * scale)),
                                 base_h, cap);
}

void compute_capped_temp_rt_size(int32_t logical_w, int32_t logical_h, uint32_t screen_rt_w,
                                 uint32_t screen_rt_h, uint32_t max_rt_dim, uint32_t& out_w,
                                 uint32_t& out_h) noexcept {
    const uint32_t cap = std::max<uint32_t>(1u, max_rt_dim);
    const uint32_t bw =
        static_cast<uint32_t>(std::clamp<int32_t>(logical_w, 1, static_cast<int32_t>(cap)));
    const uint32_t bh =
        static_cast<uint32_t>(std::clamp<int32_t>(logical_h, 1, static_cast<int32_t>(cap)));
    out_w = bw;
    out_h = bh;
    if (screen_rt_w == 0u || screen_rt_h == 0u) return;

    // Portrait character RTs (e.g. 1500x3000, 2894x4096) never exceed the physical framebuffer
    // height on screen; landscape/square RTs never need more total pixels than the framebuffer.
    const uint32_t max_portrait_h = std::max<uint32_t>(1440u, screen_rt_h);
    const uint32_t max_landscape_w = std::max<uint32_t>(2560u, screen_rt_w);
    const double max_area =
        std::max<double>(static_cast<double>(screen_rt_w) * static_cast<double>(screen_rt_h),
                         2560.0 * 1440.0);
    double scale = 1.0;
    if (bh > bw && bh > max_portrait_h) {
        scale = std::min(scale, static_cast<double>(max_portrait_h) / static_cast<double>(bh));
    } else if (bw > max_landscape_w) {
        scale = std::min(scale, static_cast<double>(max_landscape_w) / static_cast<double>(bw));
    }
    const double area = static_cast<double>(bw) * static_cast<double>(bh);
    if (area > max_area) {
        scale = std::min(scale, std::sqrt(max_area / area));
    }
    if (scale < 0.999) {
        out_w = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::round(static_cast<double>(bw) * scale)), 1u, cap);
        out_h = std::clamp<uint32_t>(
            static_cast<uint32_t>(std::round(static_cast<double>(bh) * scale)), 1u, cap);
    }
}

Color PlayerFrameRenderer::resolve_tone_lut_tint(const NativeAssetObject* tone_tex) {
    if (!tone_tex || tone_tex->class_id != 28) return kDefaultToneDimRgb;
    if (!tone_tex->runtime_rgba.empty() && tone_tex->rt_width > 0 && tone_tex->rt_height > 0) {
        return compute_tone_lut_tint_from_rgba(tone_tex->runtime_rgba,
                                               static_cast<uint32_t>(tone_tex->rt_width),
                                               static_cast<uint32_t>(tone_tex->rt_height));
    }
    if (tone_tex->file_key.empty() || tone_tex->path_id == 0) return kDefaultToneDimRgb;
    const std::string key = tone_tex->file_key + "#" + std::to_string(tone_tex->path_id);
    if (auto it = tone_lut_tint_cache_.find(key); it != tone_lut_tint_cache_.end()) {
        return it->second;
    }
    Color tint = kDefaultToneDimRgb;
    std::string fail_reason;
    if (auto sf_r = assets_.load_file(tone_tex->file_key); sf_r && sf_r.value()) {
        if (auto ref_r = assets_.find_object(*sf_r.value(), tone_tex->path_id);
            ref_r && (!ref_r.value().object || ref_r.value().object->class_id == 28)) {
            if (auto meta_r = decode_texture2d_meta(ref_r.value().payload,
                                                    sf_r.value()->file.unity_version,
                                                    sf_r.value()->file.header.big_endian);
                meta_r && meta_r.value().width > 0 && meta_r.value().height > 0) {
                if (auto dec_r = assets_.decode_texture_rgba8(
                        *sf_r.value(), meta_r.value(), ref_r.value().payload, 256u);
                    dec_r && dec_r.value().width > 0u && dec_r.value().height > 0u) {
                    tint = compute_tone_lut_tint_from_rgba(dec_r.value().pixels,
                                                           dec_r.value().width,
                                                           dec_r.value().height);
                    if (config_.log_texture_uploads) {
                        std::printf("[TONE-LUT] \"%s\" (%s) %ux%u fmt=%s -> rgb=(%.3f,%.3f,%.3f)\n",
                                    meta_r.value().name.c_str(), key.c_str(), dec_r.value().width,
                                    dec_r.value().height,
                                    texture_format_name(meta_r.value().texture_format), tint.r,
                                    tint.g, tint.b);
                    }
                } else {
                    fail_reason =
                        std::string("decode_rgba8 fmt=") +
                        texture_format_name(meta_r.value().texture_format) + ": " +
                        (dec_r ? "empty" : dec_r.error().message);
                }
            } else {
                fail_reason = meta_r ? "bad_meta_dim" : ("meta: " + meta_r.error().message);
            }
        } else {
            fail_reason = ref_r ? "non_tex2d" : ("find_obj: " + ref_r.error().message);
        }
    } else {
        fail_reason = sf_r ? "null_sf" : ("load_file: " + sf_r.error().message);
    }
    if (!fail_reason.empty() && config_.log_texture_uploads) {
        std::printf("[TONE-LUT] fallback \"%s\" (%s): %s -> rgb=(%.3f,%.3f,%.3f)\n",
                    tone_tex->name_utf8.c_str(), key.c_str(), fail_reason.c_str(), tint.r, tint.g,
                    tint.b);
    }
    tone_lut_tint_cache_.emplace(key, tint);
    return tint;
}

const PlayerFrameRenderer::SpriteTrimPadding* PlayerFrameRenderer::lookup_sprite_trim_padding(
    const NativeAssetObject* sp) {
    if (!sp || sp->class_id != 213 || sp->file_key.empty() || sp->path_id == 0) return nullptr;
    auto& entry = sprite_trim_cache_[sp];
    if (entry.resolved) return entry.has_trim ? &entry : nullptr;
    entry.resolved = true;

    auto sf_r = assets_.load_file(sp->file_key);
    if (!sf_r || !sf_r.value()) return nullptr;
    auto obj_r = assets_.find_object(*sf_r.value(), sp->path_id);
    if (!obj_r || obj_r.value().payload.empty()) return nullptr;
    auto dec_r = decode_sprite(obj_r.value().payload, sf_r.value()->file.header.big_endian);
    if (!dec_r) return nullptr;
    const auto& sd = dec_r.value();
    if (sd.rect.width <= 0.5f || sd.rect.height <= 0.5f || sd.sprite_atlas.path_id == 0) {
        return nullptr;
    }

    auto aref_r = assets_.resolve_pptr(*sf_r.value(), sd.sprite_atlas);
    if (!aref_r || !aref_r.value().file || !aref_r.value().object ||
        aref_r.value().object->class_id != 687078895) {
        return nullptr;
    }
    const std::string akey =
        aref_r.value().file->key + "#" + std::to_string(aref_r.value().object->path_id);
    auto ait = sprite_atlas_cache_.find(akey);
    if (ait == sprite_atlas_cache_.end()) {
        auto ar = decode_sprite_atlas(aref_r.value().payload,
                                      aref_r.value().file->file.unity_version,
                                      aref_r.value().file->file.header.big_endian);
        if (!ar) return nullptr;
        ait = sprite_atlas_cache_.emplace(akey, std::move(ar.value())).first;
    }
    const auto& atlas = ait->second;
    const SpriteAtlasData* matched = nullptr;
    for (const auto& [rdk, sdata] : atlas.render_data_map) {
        if (rdk == sd.render_data_key) {
            matched = &sdata;
            break;
        }
    }
    if (!matched) {
        for (size_t i = 0; i < atlas.packed_sprite_names.size() &&
                           i < atlas.render_data_map.size();
             ++i) {
            if (atlas.packed_sprite_names[i] == sd.name) {
                matched = &atlas.render_data_map[i].second;
                break;
            }
        }
    }
    if (!matched) return nullptr;
    const float ow = sd.rect.width;
    const float oh = sd.rect.height;
    const float tw = matched->texture_rect.width;
    const float th = matched->texture_rect.height;
    if (tw <= 0.5f || th <= 0.5f) return nullptr;
    if (ow <= tw + 0.5f && oh <= th + 0.5f) return nullptr;
    // SpriteAtlasData.texture_rect_offset is the bottom-left pixel offset of the trimmed
    // textureRect inside the original untrimmed Sprite.rect (Unity Y-up).
    const float off_x = std::clamp(matched->texture_rect_offset.x, 0.0f, std::max(0.0f, ow - tw));
    const float off_y = std::clamp(matched->texture_rect_offset.y, 0.0f, std::max(0.0f, oh - th));
    entry.orig_w = ow;
    entry.orig_h = oh;
    entry.left_frac = off_x / ow;
    entry.w_frac = std::clamp(tw / ow, 0.0f, 1.0f - entry.left_frac);
    const float bottom_frac = off_y / oh;
    entry.h_frac = std::clamp(th / oh, 0.0f, 1.0f - bottom_frac);
    entry.top_frac = std::max(0.0f, 1.0f - bottom_frac - entry.h_frac);
    entry.has_trim = true;
    return &entry;
}

PlayerFrameRenderer::PlayerFrameRenderer(AssetDatabase& assets, UnityObjectBridge& bridge,
                                         PlayerRendererConfig config, TextRasterizerOps text_ops)
    : assets_(assets), bridge_(bridge), config_(config), text_ops_(std::move(text_ops)) {}

PlayerFrameRenderer::~PlayerFrameRenderer() = default;

void PlayerFrameRenderer::enqueue_texture(BoundTextureRequest req) {
    tex_queue_.push_back(std::move(req));
}

void PlayerFrameRenderer::clear_cubism_caches() {
    cubism_mcache_.clear();
    cubism_dcache_.clear();
}

void PlayerFrameRenderer::destroy_gpu_resources(RenderBackend& backend) {
    for (auto& [k, e] : gpu_textures_) {
        (void)k;
        if (e.handle != kNullTextureHandle) backend.destroy_texture(e.handle);
    }
    gpu_textures_.clear();
    gpu_tex_bytes_ = 0u;
    runtime_tex_gens_.clear();
    failed_textures_.clear();
    for (auto& [k, e] : cam_rt_gpu_) {
        (void)k;
        if (e.handle != kNullTextureHandle) backend.destroy_texture(e.handle);
    }
    cam_rt_gpu_.clear();
    cam_rt_views_.clear();
    rt_blit_sources_.clear();
    cam_rt_bytes_ = 0u;
    for (auto h : mask_rt_pool_) {
        if (h != kNullTextureHandle) backend.destroy_texture(h);
    }
    mask_rt_pool_.clear();
    mask_rt_sizes_.clear();
    for (auto h : thumb_mask_rt_pool_) {
        if (h != kNullTextureHandle) backend.destroy_texture(h);
    }
    thumb_mask_rt_pool_.clear();
    thumb_mask_rt_sizes_.clear();
    if (sprite_mask_rt_ != kNullTextureHandle) {
        backend.destroy_texture(sprite_mask_rt_);
        sprite_mask_rt_ = kNullTextureHandle;
        sprite_mask_rt_w_ = 0u;
        sprite_mask_rt_h_ = 0u;
    }
    if (ui_mask_rt_ != kNullTextureHandle) {
        backend.destroy_texture(ui_mask_rt_);
        ui_mask_rt_ = kNullTextureHandle;
        ui_mask_rt_w_ = 0u;
        ui_mask_rt_h_ = 0u;
    }
    for (auto& [k, e] : text_textures_) {
        (void)k;
        if (e.handle != kNullTextureHandle) backend.destroy_texture(e.handle);
    }
    text_textures_.clear();
    text_tex_bytes_ = 0u;
    alpha_text_tex_count_ = 0u;
    text_size_cache_.clear();
    sprite_trim_cache_.clear();
    sprite_atlas_cache_.clear();
    tone_lut_tint_cache_.clear();
    cubism_dcache_.clear();
    bg_materials_.clear();
    active_bg_key_.clear();
    active_bg_file_key_.clear();
    active_bg_path_id_ = 0;
    active_bg_tex_ptr_ = nullptr;
    loading_hold_until_ms_ = 0;
}

void PlayerFrameRenderer::evict_texture(RenderBackend& backend, const NativeAssetObject* obj) {
    if (!obj) return;
    if (auto it = cam_rt_gpu_.find(obj); it != cam_rt_gpu_.end()) {
        if (it->second.handle != kNullTextureHandle) backend.destroy_texture(it->second.handle);
        cam_rt_bytes_ =
            (cam_rt_bytes_ >= it->second.gpu_bytes) ? (cam_rt_bytes_ - it->second.gpu_bytes) : 0u;
        cam_rt_gpu_.erase(it);
    }
    cam_rt_views_.erase(obj);
    rt_blit_sources_.erase(obj);

    const std::string rt_key = "rt#" + std::to_string(obj->instance_id);
    if (auto it = gpu_textures_.find(rt_key); it != gpu_textures_.end()) {
        if (it->second.handle != kNullTextureHandle) backend.destroy_texture(it->second.handle);
        gpu_tex_bytes_ =
            (gpu_tex_bytes_ >= it->second.gpu_bytes) ? (gpu_tex_bytes_ - it->second.gpu_bytes) : 0u;
        gpu_textures_.erase(it);
    }
    runtime_tex_gens_.erase(rt_key);
    bridge_detail::clear_runtime_texture_non_readable(&bridge_, obj->instance_id);

    if (!obj->file_key.empty() && obj->path_id != 0) {
        const std::string fkey = obj->file_key + "#" + std::to_string(obj->path_id);
        if (auto it = gpu_textures_.find(fkey); it != gpu_textures_.end()) {
            if (it->second.handle != kNullTextureHandle) backend.destroy_texture(it->second.handle);
            gpu_tex_bytes_ = (gpu_tex_bytes_ >= it->second.gpu_bytes)
                                 ? (gpu_tex_bytes_ - it->second.gpu_bytes)
                                 : 0u;
            gpu_textures_.erase(it);
        }
        failed_textures_.erase(fkey);
    }

    bg_materials_.erase(std::remove(bg_materials_.begin(), bg_materials_.end(), obj),
                        bg_materials_.end());
    cubism_dcache_.erase(obj);
    sprite_trim_cache_.erase(obj);
    if (active_bg_tex_ptr_ == obj) {
        active_bg_tex_ptr_ = nullptr;
        active_bg_key_.clear();
    }
}

size_t PlayerFrameRenderer::evict_textures_for_file(RenderBackend& backend,
                                                    const std::string& file_key) {
    if (file_key.empty()) return 0u;
    const std::string prefix = to_lower_ascii(file_key) + "#";
    size_t evicted = 0u;
    for (auto it = gpu_textures_.begin(); it != gpu_textures_.end();) {
        if (to_lower_ascii(it->first).starts_with(prefix)) {
            if (it->second.handle != kNullTextureHandle) backend.destroy_texture(it->second.handle);
            gpu_tex_bytes_ = (gpu_tex_bytes_ >= it->second.gpu_bytes)
                                 ? (gpu_tex_bytes_ - it->second.gpu_bytes)
                                 : 0u;
            it = gpu_textures_.erase(it);
            ++evicted;
        } else {
            ++it;
        }
    }
    for (auto it = failed_textures_.begin(); it != failed_textures_.end();) {
        if (to_lower_ascii(*it).starts_with(prefix)) it = failed_textures_.erase(it);
        else ++it;
    }
    for (auto it = sdf_fonts_.begin(); it != sdf_fonts_.end();) {
        if (to_lower_ascii(it->first).starts_with(prefix)) it = sdf_fonts_.erase(it);
        else ++it;
    }
    for (auto it = sprite_atlas_cache_.begin(); it != sprite_atlas_cache_.end();) {
        if (to_lower_ascii(it->first).starts_with(prefix)) it = sprite_atlas_cache_.erase(it);
        else ++it;
    }
    for (auto it = tone_lut_tint_cache_.begin(); it != tone_lut_tint_cache_.end();) {
        if (to_lower_ascii(it->first).starts_with(prefix)) it = tone_lut_tint_cache_.erase(it);
        else ++it;
    }
    if (to_lower_ascii(active_bg_file_key_) == to_lower_ascii(file_key)) {
        active_bg_file_key_.clear();
        active_bg_path_id_ = 0;
        active_bg_key_.clear();
    }
    return evicted;
}

void PlayerFrameRenderer::evict_gpu_textures_if_needed(RenderBackend& backend, int64_t frame_idx) {
    if (config_.gpu_texture_budget_bytes == 0u) return;
    while (gpu_tex_bytes_ > config_.gpu_texture_budget_bytes) {
        auto victim = gpu_textures_.end();
        for (auto it = gpu_textures_.begin(); it != gpu_textures_.end(); ++it) {
            if (!it->second.evictable) continue;
            if (it->second.last_frame >= frame_idx - 2) continue;
            if (victim == gpu_textures_.end() ||
                it->second.last_frame < victim->second.last_frame ||
                (it->second.last_frame == victim->second.last_frame &&
                 it->second.gpu_bytes > victim->second.gpu_bytes)) {
                victim = it;
            }
        }
        if (victim == gpu_textures_.end()) break;
        if (victim->second.handle != kNullTextureHandle) {
            backend.destroy_texture(victim->second.handle);
        }
        gpu_tex_bytes_ = (gpu_tex_bytes_ >= victim->second.gpu_bytes)
                             ? (gpu_tex_bytes_ - victim->second.gpu_bytes)
                             : 0u;
        gpu_textures_.erase(victim);
    }
}

void PlayerFrameRenderer::evict_cam_rts_if_needed(RenderBackend& backend, int64_t frame_idx) {
    // 1. Always evict RTs idle for >600 frames (~10s), or >8 frames when >16 RTs are live.
    const int64_t stale_limit = (cam_rt_gpu_.size() > 16u) ? 8 : 600;
    for (auto it = cam_rt_gpu_.begin(); it != cam_rt_gpu_.end();) {
        if (frame_idx - it->second.last_frame > stale_limit) {
            if (it->second.handle != kNullTextureHandle) {
                backend.destroy_texture(it->second.handle);
            }
            cam_rt_bytes_ = (cam_rt_bytes_ >= it->second.gpu_bytes)
                                ? (cam_rt_bytes_ - it->second.gpu_bytes)
                                : 0u;
            cam_rt_views_.erase(it->first);
            it = cam_rt_gpu_.erase(it);
        } else {
            ++it;
        }
    }
    // 2. Byte-budgeted LRU eviction for idle character/offscreen RTs.
    // Under heavy pressure (>2x budget), evict non-current RTs idle for >2 frames down to budget
    // so transient character swaps never pile up hundreds of MB; otherwise retain for >120 frames.
    if (config_.cam_rt_budget_bytes == 0u) return;
    const int64_t idle_threshold =
        (cam_rt_bytes_ > config_.cam_rt_budget_bytes * 2u) ? 2 : 120;
    while (cam_rt_bytes_ > config_.cam_rt_budget_bytes) {
        auto victim = cam_rt_gpu_.end();
        for (auto it = cam_rt_gpu_.begin(); it != cam_rt_gpu_.end(); ++it) {
            if (frame_idx - it->second.last_frame <= idle_threshold) continue;
            if (victim == cam_rt_gpu_.end() || it->second.last_frame < victim->second.last_frame ||
                (it->second.last_frame == victim->second.last_frame &&
                 it->second.gpu_bytes > victim->second.gpu_bytes)) {
                victim = it;
            }
        }
        if (victim == cam_rt_gpu_.end()) break;
        if (victim->second.handle != kNullTextureHandle) {
            backend.destroy_texture(victim->second.handle);
        }
        cam_rt_bytes_ = (cam_rt_bytes_ >= victim->second.gpu_bytes)
                            ? (cam_rt_bytes_ - victim->second.gpu_bytes)
                            : 0u;
        cam_rt_views_.erase(victim->first);
        cam_rt_gpu_.erase(victim);
    }
}

void PlayerFrameRenderer::evict_text_textures_if_needed(RenderBackend& backend,
                                                        const std::string* pinned_key) {
    auto erase_victim = [&](std::unordered_map<std::string, TextTextureEntry>::iterator victim) {
        if (victim->second.handle != kNullTextureHandle) {
            backend.destroy_texture(victim->second.handle);
        }
        text_tex_bytes_ = (text_tex_bytes_ >= victim->second.byte_size)
                              ? (text_tex_bytes_ - victim->second.byte_size)
                              : 0u;
        if (victim->second.has_alpha_tags && alpha_text_tex_count_ > 0u) {
            --alpha_text_tex_count_;
        }
        text_textures_.erase(victim);
    };

    // 1. Aggressively evict typewriter <alpha=#XX> variants so dialogue reveals never bloat VRAM.
    if (config_.max_alpha_text_textures > 0u) {
        while (alpha_text_tex_count_ > config_.max_alpha_text_textures) {
            auto victim = text_textures_.end();
            for (auto it = text_textures_.begin(); it != text_textures_.end(); ++it) {
                if (!it->second.has_alpha_tags) continue;
                if (pinned_key && it->first == *pinned_key) continue;
                if (it->second.last_frame >= current_frame_idx_ &&
                    alpha_text_tex_count_ <= config_.max_alpha_text_textures * 2u) {
                    continue;
                }
                if (victim == text_textures_.end() ||
                    it->second.last_frame < victim->second.last_frame) {
                    victim = it;
                }
            }
            if (victim == text_textures_.end()) break;
            erase_victim(victim);
        }
    }

    // 2. Enforce overall text texture byte & count budget via LRU.
    while ((config_.text_texture_budget_bytes > 0u &&
            text_tex_bytes_ > config_.text_texture_budget_bytes) ||
           (config_.max_text_textures > 0u && text_textures_.size() > config_.max_text_textures)) {
        auto victim = text_textures_.end();
        const bool emergency =
            (config_.max_text_textures > 0u && text_textures_.size() > config_.max_text_textures * 2u);
        for (auto it = text_textures_.begin(); it != text_textures_.end(); ++it) {
            if (pinned_key && it->first == *pinned_key) continue;
            if (!emergency && it->second.last_frame >= current_frame_idx_) continue;
            if (victim == text_textures_.end() ||
                it->second.last_frame < victim->second.last_frame ||
                (it->second.last_frame == victim->second.last_frame &&
                 it->second.has_alpha_tags && !victim->second.has_alpha_tags)) {
                victim = it;
            }
        }
        if (victim == text_textures_.end()) break;
        erase_victim(victim);
    }
}

const TmpSdfFont* PlayerFrameRenderer::get_tmp_sdf_font(const NativeAssetObject* font_nat) {
    if (!font_nat || font_nat->class_id != 114 || font_nat->file_key.empty() ||
        font_nat->path_id == 0) {
        return nullptr;
    }
    const std::string fkey = font_nat->file_key + "#" + std::to_string(font_nat->path_id);
    if (auto it = sdf_fonts_.find(fkey); it != sdf_fonts_.end()) {
        return it->second.get();
    }
    auto loaded = try_load_tmp_sdf_font(assets_, font_nat->file_key, font_nat->path_id);
    const TmpSdfFont* raw = loaded.get();
    sdf_fonts_.emplace(fkey, std::move(loaded));
    return raw;
}

const GpuTextureEntry* PlayerFrameRenderer::ensure_gpu_texture(RenderBackend& backend,
                                                               const std::string& file_key,
                                                               int64_t path_id, int32_t name_id,
                                                               int frame_idx) {
    if (file_key.empty() || path_id == 0) return nullptr;
    const std::string key = file_key + "#" + std::to_string(path_id);
    if (auto it = gpu_textures_.find(key); it != gpu_textures_.end()) {
        it->second.last_frame = frame_idx;
        return &it->second;
    }
    if (failed_textures_.contains(key)) return nullptr;
    auto sf_r = assets_.load_file(file_key);
    if (!sf_r) {
        if (config_.log_texture_failures) {
            std::printf("[TEX-FAIL] %s load_file: %s\n", key.c_str(),
                        sf_r.error().message.c_str());
        }
        failed_textures_.insert(key);
        return nullptr;
    }
    auto ref_r = assets_.find_object(*sf_r.value(), path_id);
    if (!ref_r) {
        if (config_.log_texture_failures) {
            std::printf("[TEX-FAIL] %s find_object: %s\n", key.c_str(),
                        ref_r.error().message.c_str());
        }
        failed_textures_.insert(key);
        return nullptr;
    }
    if (ref_r.value().object && ref_r.value().object->class_id != 28) {
        failed_textures_.insert(key);
        return nullptr;
    }
    auto meta_r = decode_texture2d_meta(ref_r.value().payload, sf_r.value()->file.unity_version,
                                        sf_r.value()->file.header.big_endian);
    constexpr int32_t kHardMaxTextureMetaDim = 32768;
    const uint32_t max_dim = std::max<uint32_t>(64u, config_.max_texture_dim);
    if (!meta_r || meta_r.value().width < 1 || meta_r.value().height < 1 ||
        meta_r.value().width > kHardMaxTextureMetaDim ||
        meta_r.value().height > kHardMaxTextureMetaDim) {
        if (config_.log_texture_failures) {
            std::printf("[TEX-FAIL] %s meta: %s\n", key.c_str(),
                        meta_r ? ("dim=" + std::to_string(meta_r.value().width) + "x" +
                                  std::to_string(meta_r.value().height))
                                     .c_str()
                               : meta_r.error().message.c_str());
        }
        failed_textures_.insert(key);
        return nullptr;
    }
    const auto& meta = meta_r.value();
    const uint32_t mw = static_cast<uint32_t>(meta.width);
    const uint32_t mh = static_cast<uint32_t>(meta.height);

    TextureHandle uploaded_handle = kNullTextureHandle;
    uint32_t uploaded_w = mw;
    uint32_t uploaded_h = mh;
    size_t gpu_bytes = 0u;
    const char* gpu_fmt_label = "RGBA8";

    // Prefer native GPU compressed upload (BC1/BC3/BC7, including Crunch -> BC1/BC3) when
    // dimensions are 4x4-aligned and supported by the active RenderBackend. For raw BCn stream
    // textures, upload in bounded 1 MB row strips (below macOS MALLOC_LARGE cache threshold) so
    // 32-128 MB atlases never allocate a full-size CPU vector or retain empty MALLOC_LARGE pages.
    bool used_stream_upload = false;
    if ((mw % 4u) == 0u && (mh % 4u) == 0u) {
        if (auto want_comp = unity_format_to_compressed(meta.texture_format);
            want_comp && backend.supports_compressed_texture(*want_comp)) {
            if ((meta.texture_format == 10 || meta.texture_format == 12 ||
                 meta.texture_format == 25) &&
                backend.supports_streaming_compressed_upload()) {
                constexpr size_t kStreamChunkCap = 1u * 1024u * 1024u;
                TextureHandle stream_handle = kNullTextureHandle;
                uint32_t sw = 0u, sh = 0u;
                size_t stotal = 0u;
                const bool streamed = assets_.stream_texture_mip0_strips(
                    *sf_r.value(), meta, max_dim, kStreamChunkCap,
                    [&](uint32_t cw, uint32_t ch, int32_t cfmt, size_t total_bytes) -> bool {
                        auto ac = unity_format_to_compressed(cfmt);
                        if (!ac || !backend.supports_compressed_texture(*ac)) return false;
                        auto thr = backend.create_texture_compressed_empty(
                            cw, ch, *ac, /*origin_bottom_left=*/true);
                        if (!thr) return false;
                        stream_handle = thr.value();
                        sw = cw;
                        sh = ch;
                        stotal = total_bytes;
                        gpu_fmt_label = compressed_format_label(*ac);
                        return true;
                    },
                    [&](uint32_t y_off, uint32_t h_rows,
                        std::span<const uint8_t> strip_blocks) -> bool {
                        return stream_handle != kNullTextureHandle &&
                               backend.upload_texture_compressed_rows(stream_handle, y_off, h_rows,
                                                                      strip_blocks);
                    });
                if (streamed && stream_handle != kNullTextureHandle) {
                    uploaded_handle = stream_handle;
                    uploaded_w = sw;
                    uploaded_h = sh;
                    gpu_bytes = stotal;
                    used_stream_upload = true;
                } else if (stream_handle != kNullTextureHandle) {
                    backend.destroy_texture(stream_handle);
                }
            }
            if (uploaded_handle == kNullTextureHandle) {
                auto mip0_r = assets_.extract_texture_mip0(*sf_r.value(), meta,
                                                           ref_r.value().payload, max_dim);
                if (mip0_r) {
                    const auto& c = mip0_r.value();
                    auto actual_comp = unity_format_to_compressed(c.unity_format);
                    if (actual_comp && backend.supports_compressed_texture(*actual_comp)) {
                        auto th_r = backend.create_texture_compressed(
                            c.width, c.height, *actual_comp, c.blocks, /*origin_bottom_left=*/true);
                        if (th_r) {
                            uploaded_handle = th_r.value();
                            uploaded_w = c.width;
                            uploaded_h = c.height;
                            gpu_bytes = c.blocks.size();
                            gpu_fmt_label = compressed_format_label(*actual_comp);
                        }
                    }
                }
            }
        }
    }

    if (uploaded_handle == kNullTextureHandle) {
        auto dec_r =
            assets_.decode_texture_rgba8(*sf_r.value(), meta, ref_r.value().payload, max_dim);
        if (!dec_r) {
            if (config_.log_texture_failures) {
                std::printf("[TEX-FAIL] %s name=\"%s\" %dx%d fmt=%s(%d): %s\n", key.c_str(),
                            meta.name.c_str(), meta.width, meta.height,
                            texture_format_name(meta.texture_format), meta.texture_format,
                            dec_r.error().message.c_str());
            }
            failed_textures_.insert(key);
            return nullptr;
        }
        auto th_r = backend.create_texture_rgba8(dec_r.value().width, dec_r.value().height,
                                                 dec_r.value().pixels);
        if (!th_r) {
            failed_textures_.insert(key);
            return nullptr;
        }
        uploaded_handle = th_r.value();
        uploaded_w = dec_r.value().width;
        uploaded_h = dec_r.value().height;
        gpu_bytes = static_cast<size_t>(uploaded_w) * static_cast<size_t>(uploaded_h) * 4u;
    }

    ++tex_uploaded_;
    gpu_tex_bytes_ += gpu_bytes;
    // Preserve logical Texture2D dimensions (mw, mh) on the cache entry so Sprite.m_Rect pixel
    // coordinates continue to map accurately to normalized [0..1] UVs even when a lower mip or
    // downsampled copy was uploaded to fit config_.max_texture_dim.
    auto [it, _] = gpu_textures_.emplace(
        key, GpuTextureEntry{uploaded_handle, mw, mh, meta.name, frame_idx,
                             gpu_bytes, /*evictable=*/true, meta.texture_format});
    if (config_.log_texture_uploads) {
        std::printf("[TEX] uploaded \"%s\" (%s) %ux%u", meta.name.c_str(), key.c_str(), mw, mh);
        if (uploaded_w != mw || uploaded_h != mh) {
            std::printf(" (gpu=%ux%u)", uploaded_w, uploaded_h);
        }
        std::printf(" mips=%d fmt=%s gpu=%s (%.2f MB) stream=%d name_id=%d frame=%d\n",
                    meta.mip_count, texture_format_name(meta.texture_format), gpu_fmt_label,
                    static_cast<double>(gpu_bytes) / (1024.0 * 1024.0), used_stream_upload ? 1 : 0,
                    name_id, frame_idx);
    }
    return &it->second;
}

const GpuTextureEntry* PlayerFrameRenderer::ensure_gpu_texture_obj(RenderBackend& backend,
                                                                   const NativeAssetObject* tex_nat,
                                                                   int32_t name_id,
                                                                   int frame_idx) {
    if (!tex_nat) return nullptr;
    if (tex_nat->class_id == 84) {
        if (auto it = cam_rt_gpu_.find(tex_nat);
            it != cam_rt_gpu_.end() && it->second.handle != kNullTextureHandle) {
            it->second.last_frame = frame_idx;
            it->second.last_sampled_frame = frame_idx;
            auto& slot = cam_rt_views_[tex_nat];
            slot = GpuTextureEntry{it->second.handle, it->second.width, it->second.height,
                                   tex_nat->name_utf8, frame_idx, it->second.gpu_bytes, false, 0};
            return &slot;
        }
        // Fall through to runtime_rgba when this RenderTexture was populated via Camera.Render().
    }
    // Check already-uploaded runtime GPU textures first so textures whose CPU-side
    // runtime_rgba was released after Texture2D.Apply(..., makeNoLongerReadable=true)
    // keep rendering from their live GPU handle without re-upload.
    const std::string rt_key = "rt#" + std::to_string(tex_nat->instance_id);
    if (auto it = gpu_textures_.find(rt_key); it != gpu_textures_.end()) {
        const auto git = runtime_tex_gens_.find(rt_key);
        if (git != runtime_tex_gens_.end() && git->second == tex_nat->runtime_tex_gen) {
            it->second.last_frame = frame_idx;
            if (release_runtime_rgba_if_non_readable(bridge_,
                                                     const_cast<NativeAssetObject*>(tex_nat))) {
                it->second.evictable = false;
            }
            return &it->second;
        }
        if (!tex_nat->runtime_rgba.empty() && tex_nat->rt_width > 0 && tex_nat->rt_height > 0 &&
            it->second.width == static_cast<uint32_t>(tex_nat->rt_width) &&
            it->second.height == static_cast<uint32_t>(tex_nat->rt_height) &&
            it->second.handle != kNullTextureHandle) {
            std::vector<uint8_t> flipped;
            std::span<const uint8_t> upload_pixels = tex_nat->runtime_rgba;
            if (tex_nat->runtime_rgba_bottom_up) {
                const size_t w = static_cast<size_t>(tex_nat->rt_width);
                const size_t h = static_cast<size_t>(tex_nat->rt_height);
                const size_t rb = w * 4u;
                if (tex_nat->runtime_rgba.size() >= rb * h) {
                    flipped.resize(rb * h);
                    for (size_t y = 0; y < h; ++y) {
                        std::memcpy(flipped.data() + (h - 1u - y) * rb,
                                    tex_nat->runtime_rgba.data() + y * rb, rb);
                    }
                    upload_pixels = flipped;
                }
            }
            if (backend.update_texture_rgba8(it->second.handle, it->second.width, it->second.height,
                                             upload_pixels)) {
                it->second.last_frame = frame_idx;
                runtime_tex_gens_[rt_key] = tex_nat->runtime_tex_gen;
                if (release_runtime_rgba_if_non_readable(bridge_,
                                                         const_cast<NativeAssetObject*>(tex_nat))) {
                    it->second.evictable = false;
                }
                return &it->second;
            }
        }
        if (it->second.handle != kNullTextureHandle) {
            backend.destroy_texture(it->second.handle);
        }
        gpu_tex_bytes_ = (gpu_tex_bytes_ >= it->second.gpu_bytes)
                             ? (gpu_tex_bytes_ - it->second.gpu_bytes)
                             : 0u;
        gpu_textures_.erase(it);
    }
    if (!tex_nat->runtime_rgba.empty() && tex_nat->rt_width > 0 && tex_nat->rt_height > 0) {
        std::vector<uint8_t> flipped;
        std::span<const uint8_t> upload_pixels = tex_nat->runtime_rgba;
        if (tex_nat->runtime_rgba_bottom_up) {
            const size_t w = static_cast<size_t>(tex_nat->rt_width);
            const size_t h = static_cast<size_t>(tex_nat->rt_height);
            const size_t rb = w * 4u;
            if (tex_nat->runtime_rgba.size() >= rb * h) {
                flipped.resize(rb * h);
                for (size_t y = 0; y < h; ++y) {
                    std::memcpy(flipped.data() + (h - 1u - y) * rb,
                                tex_nat->runtime_rgba.data() + y * rb, rb);
                }
                upload_pixels = flipped;
            }
        }
        const uint32_t w = static_cast<uint32_t>(tex_nat->rt_width);
        const uint32_t h = static_cast<uint32_t>(tex_nat->rt_height);
        auto th_r = backend.create_texture_rgba8(w, h, upload_pixels);
        if (!th_r) return nullptr;
        ++tex_uploaded_;
        const size_t gpu_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
        gpu_tex_bytes_ += gpu_bytes;
        runtime_tex_gens_[rt_key] = tex_nat->runtime_tex_gen;
        const bool released_cpu = release_runtime_rgba_if_non_readable(
            bridge_, const_cast<NativeAssetObject*>(tex_nat));
        const bool evictable = !released_cpu && (tex_nat->class_id != 84);
        auto [it, _] = gpu_textures_.emplace(
            rt_key, GpuTextureEntry{th_r.value(), w, h, tex_nat->name_utf8, frame_idx, gpu_bytes,
                                    evictable, tex_nat->tex_unity_format});
        return &it->second;
    }
    if (tex_nat->class_id == 84) return nullptr;
    if (!tex_nat->file_key.empty() && tex_nat->path_id != 0) {
        return ensure_gpu_texture(backend, tex_nat->file_key, tex_nat->path_id, name_id, frame_idx);
    }
    return nullptr;
}

void PlayerFrameRenderer::upload_queued_textures(RenderBackend&, int) {
    // Track background material bindings lazily from lightweight metadata without eagerly
    // decoding/uploading offscreen textures until they are actually drawn in render_frame().
    for (const auto& req : tex_queue_) {
        const std::string_view pname = bridge_.shader_prop_name(req.name_id);
        const bool is_bg_slot =
            (pname == "_MainTex" || pname == "_TransitionTex" || pname.empty());
        if (!is_bg_slot) continue;

        int32_t tw = req.w;
        int32_t th = req.h;
        if ((tw <= 0 || th <= 0) && req.tex_ptr) {
            tw = req.tex_ptr->rt_width;
            th = req.tex_ptr->rt_height;
        }
        const std::string fkey =
            !req.file_key.empty() ? req.file_key : (req.tex_ptr ? req.tex_ptr->file_key : "");
        const int64_t pid =
            (req.path_id != 0) ? req.path_id : (req.tex_ptr ? req.tex_ptr->path_id : 0);
        if ((tw <= 0 || th <= 0) && !fkey.empty() && pid != 0) {
            const std::string key = fkey + "#" + std::to_string(pid);
            if (auto it = gpu_textures_.find(key); it != gpu_textures_.end()) {
                tw = static_cast<int32_t>(it->second.width);
                th = static_cast<int32_t>(it->second.height);
            } else if (!failed_textures_.contains(key)) {
                if (auto sf_r = assets_.load_file(fkey); sf_r && sf_r.value()) {
                    if (auto ref_r = assets_.find_object(*sf_r.value(), pid);
                        ref_r && (!ref_r.value().object || ref_r.value().object->class_id == 28)) {
                        if (auto mr = decode_texture2d_meta(ref_r.value().payload,
                                                            sf_r.value()->file.unity_version,
                                                            sf_r.value()->file.header.big_endian);
                            mr) {
                            tw = mr.value().width;
                            th = mr.value().height;
                        }
                    }
                }
            }
        }
        if (tw >= 256 && th >= 256 && (tw >= 640 || active_bg_key_.empty())) {
            active_bg_key_ =
                fkey.empty()
                    ? ("rt#" + std::to_string(req.tex_ptr ? req.tex_ptr->instance_id : 0) + "#" +
                       std::to_string(req.tex_ptr ? req.tex_ptr->runtime_tex_gen : 0))
                    : (fkey + "#" + std::to_string(pid));
            active_bg_file_key_ = fkey;
            active_bg_path_id_ = pid;
            active_bg_tex_ptr_ = req.tex_ptr;
            if (req.mat_ptr &&
                std::find(bg_materials_.begin(), bg_materials_.end(), req.mat_ptr) ==
                    bg_materials_.end()) {
                bg_materials_.push_back(req.mat_ptr);
            }
        }
    }
    tex_queue_.clear();
}

Vec2 PlayerFrameRenderer::measure_text(const std::string& raw_text, float px_size, float max_w,
                                       const NativeAssetObject* font_nat) {
    const std::string clean = strip_rich_text_tags(raw_text);
    if (clean.empty()) return Vec2{0.0f, 0.0f};
    const std::string font_name = font_nat ? font_nat->name_utf8 : std::string{};
    const std::string norm_font = normalize_font_key(font_name);
    const bool has_ttf = !norm_font.empty() && text_ops_.has_embedded_font &&
                         text_ops_.has_embedded_font(norm_font);
    const TmpSdfFont* sdf = has_ttf ? nullptr : get_tmp_sdf_font(font_nat);
    const uint32_t bpx = static_cast<uint32_t>(std::clamp(std::round(px_size), 10.0f, 160.0f));
    const uint32_t bmw = (max_w > 16.0f) ? ((static_cast<uint32_t>(max_w) + 31u) & ~31u) : 0u;
    const std::string key = (sdf ? ("sdf:" + sdf->name) : ("pf:" + norm_font)) + ":" +
                            std::to_string(bpx) + ":" + std::to_string(bmw) + ":" + clean;
    if (auto it = text_size_cache_.find(key); it != text_size_cache_.end()) {
        return it->second;
    }
    if (text_size_cache_.size() > 512u) text_size_cache_.clear();
    Vec2 measured{};
    bool ok = false;
    if (sdf) {
        ok = sdf->measure(clean, static_cast<float>(bpx), static_cast<float>(bmw), measured);
    }
    if (!ok && text_ops_.measure) {
        ok = text_ops_.measure(clean, static_cast<float>(bpx), static_cast<float>(bmw), font_name,
                               measured);
    }
    if (!ok) {
        measured = Vec2{static_cast<float>(clean.size()) * static_cast<float>(bpx) * 0.55f + 8.0f,
                        static_cast<float>(bpx) * 1.25f + 8.0f};
    }
    text_size_cache_.emplace(key, measured);
    return measured;
}

const TextTextureEntry* PlayerFrameRenderer::get_or_create_text_tex(
    RenderBackend& backend, const std::string& raw_text, float px_size, uint32_t max_w,
    uint32_t max_h, int32_t horiz_align, const NativeAssetObject* font_nat, const Color* base_rgb,
    bool* out_baked_rgb, Color* out_uniform_rgb, float base_font_size) {
    if (out_baked_rgb) *out_baked_rgb = false;
    const RichTextAlpha rta = parse_rich_text_alpha(raw_text);
    const std::string& clean = rta.clean;
    if (clean.empty()) return nullptr;
    if (rta.uniform_color && out_uniform_rgb) {
        *out_uniform_rgb = Color{
            static_cast<float>(rta.uniform_r) / 255.0f,
            static_cast<float>(rta.uniform_g) / 255.0f,
            static_cast<float>(rta.uniform_b) / 255.0f,
            1.0f,
        };
    }
    const std::string font_name = font_nat ? font_nat->name_utf8 : std::string{};
    const std::string norm_font = normalize_font_key(font_name);
    const bool has_ttf = !norm_font.empty() && text_ops_.has_embedded_font &&
                         text_ops_.has_embedded_font(norm_font);
    const TmpSdfFont* sdf = has_ttf ? nullptr : get_tmp_sdf_font(font_nat);
    const uint32_t bucket_px =
        static_cast<uint32_t>(std::clamp(std::round(px_size), 10.0f, 320.0f));
    const uint32_t bucket_w = std::max<uint32_t>(32u, (max_w + 15u) & ~15u);
    const uint32_t bucket_h = std::max<uint32_t>(24u, (max_h + 15u) & ~15u);

    const bool want_mixed_rgb =
        rta.has_color && !rta.uniform_color && base_rgb != nullptr &&
        (sdf != nullptr || static_cast<bool>(text_ops_.rasterize_rgba) ||
         static_cast<bool>(text_ops_.rasterize_styled));
    const bool use_alpha =
        rta.has_alpha &&
        (sdf != nullptr || static_cast<bool>(text_ops_.rasterize_alpha) ||
         static_cast<bool>(text_ops_.rasterize_styled) ||
         (want_mixed_rgb && static_cast<bool>(text_ops_.rasterize_rgba)));
    const bool use_sizes = rta.has_size && static_cast<bool>(text_ops_.rasterize_styled);

    std::vector<float> char_px;
    std::string size_key;
    if (use_sizes) {
        const size_t n = rta.char_size.size();
        char_px.resize(n, static_cast<float>(bucket_px));
        for (size_t i = 0; i < n; ++i) {
            const auto& cs = rta.char_size[i];
            float p = static_cast<float>(bucket_px);
            if (cs.mode == 1u) {
                p = static_cast<float>(bucket_px) * cs.value;
            } else if (cs.mode == 2u) {
                p = (base_font_size > 0.1f) ? (static_cast<float>(bucket_px) * (cs.value / base_font_size))
                                            : cs.value;
            } else if (cs.mode == 3u) {
                p = (base_font_size > 0.1f)
                        ? (static_cast<float>(bucket_px) *
                           std::max(0.1f, (base_font_size + cs.value) / base_font_size))
                        : (static_cast<float>(bucket_px) + cs.value);
            }
            char_px[i] = std::clamp(p, 8.0f, 256.0f);
        }
        size_key = "|s:";
        size_t i = 0;
        while (i < n) {
            const int32_t q = static_cast<int32_t>(std::round(char_px[i] * 2.0f));
            size_t j = i + 1u;
            while (j < n && static_cast<int32_t>(std::round(char_px[j] * 2.0f)) == q) ++j;
            size_key += std::to_string(q);
            if (j - i > 1u) {
                size_key.push_back('x');
                size_key += std::to_string(j - i);
            }
            if (j < n) size_key.push_back(',');
            i = j;
        }
    }

    std::vector<uint8_t> q_alpha;
    std::string alpha_key;
    if (use_alpha) {
        alpha_key = quantize_and_encode_alpha_key(rta.char_alpha, q_alpha);
    }

    std::vector<uint8_t> char_rgb;
    std::vector<uint8_t> char_rgba;
    std::string color_key;
    if (want_mixed_rgb) {
        const auto to_u8 = [](float v) noexcept -> uint8_t {
            return static_cast<uint8_t>(std::clamp(std::round(v * 255.0f), 0.0f, 255.0f));
        };
        const uint8_t br = to_u8(base_rgb->r);
        const uint8_t bg = to_u8(base_rgb->g);
        const uint8_t bb = to_u8(base_rgb->b);
        const size_t n = rta.char_color.size();
        char_rgb.resize(n * 3u);
        char_rgba.resize(n * 4u);
        for (size_t i = 0; i < n; ++i) {
            const auto& cc = rta.char_color[i];
            const uint8_t r = cc.has_override ? cc.r : br;
            const uint8_t g = cc.has_override ? cc.g : bg;
            const uint8_t b = cc.has_override ? cc.b : bb;
            const uint8_t a = use_alpha ? q_alpha[i] : 255u;
            char_rgb[i * 3u + 0u] = r;
            char_rgb[i * 3u + 1u] = g;
            char_rgb[i * 3u + 2u] = b;
            char_rgba[i * 4u + 0u] = r;
            char_rgba[i * 4u + 1u] = g;
            char_rgba[i * 4u + 2u] = b;
            char_rgba[i * 4u + 3u] = a;
        }
        color_key = "|c:";
        static constexpr char kHex[] = "0123456789abcdef";
        size_t i = 0;
        while (i < n) {
            const uint8_t r = char_rgb[i * 3u + 0u];
            const uint8_t g = char_rgb[i * 3u + 1u];
            const uint8_t b = char_rgb[i * 3u + 2u];
            size_t j = i + 1u;
            while (j < n && char_rgb[j * 3u + 0u] == r && char_rgb[j * 3u + 1u] == g &&
                   char_rgb[j * 3u + 2u] == b) {
                ++j;
            }
            color_key.push_back(kHex[r >> 4u]);
            color_key.push_back(kHex[r & 0xFu]);
            color_key.push_back(kHex[g >> 4u]);
            color_key.push_back(kHex[g & 0xFu]);
            color_key.push_back(kHex[b >> 4u]);
            color_key.push_back(kHex[b & 0xFu]);
            if (j - i > 1u) {
                color_key.push_back('x');
                color_key += std::to_string(j - i);
            }
            if (j < n) color_key.push_back(',');
            i = j;
        }
    }

    const std::string key = (sdf ? ("sdf:" + sdf->name) : ("pf:" + norm_font)) + ":" +
                            std::to_string(bucket_px) + ":" + std::to_string(horiz_align) + ":" +
                            std::to_string(bucket_w) + "x" + std::to_string(bucket_h) + ":" +
                            clean + alpha_key + color_key + size_key;
    if (auto it = text_textures_.find(key); it != text_textures_.end()) {
        it->second.last_frame = current_frame_idx_;
        if (out_baked_rgb) *out_baked_rgb = want_mixed_rgb;
        return &it->second;
    }
    std::vector<uint8_t> pixels;
    uint32_t tw = 0, th = 0;
    bool ok = false;
    bool baked_rgb = false;
    if (sdf && !use_sizes) {
        ok = sdf->rasterize_rgba8(clean, static_cast<float>(bucket_px), bucket_w, bucket_h,
                                  horiz_align, pixels, tw, th, use_alpha ? &q_alpha : nullptr,
                                  want_mixed_rgb ? &char_rgb : nullptr);
        if (ok && want_mixed_rgb) baked_rgb = true;
    }
    if (!ok && use_sizes && text_ops_.rasterize_styled) {
        ok = text_ops_.rasterize_styled(clean, (!want_mixed_rgb && use_alpha) ? &q_alpha : nullptr,
                                        want_mixed_rgb ? &char_rgba : nullptr, &char_px,
                                        static_cast<float>(bucket_px), bucket_w, bucket_h,
                                        horiz_align, font_name, pixels, tw, th);
        if (ok && want_mixed_rgb) baked_rgb = true;
    }
    if (!ok && want_mixed_rgb && text_ops_.rasterize_rgba) {
        ok = text_ops_.rasterize_rgba(clean, char_rgba, static_cast<float>(bucket_px), bucket_w,
                                      bucket_h, horiz_align, font_name, pixels, tw, th);
        if (ok) baked_rgb = true;
    }
    if (!ok && use_alpha && text_ops_.rasterize_alpha) {
        ok = text_ops_.rasterize_alpha(clean, q_alpha, static_cast<float>(bucket_px), bucket_w,
                                       bucket_h, horiz_align, font_name, pixels, tw, th);
    }
    if (!ok && text_ops_.rasterize) {
        ok = text_ops_.rasterize(clean, static_cast<float>(bucket_px), bucket_w, bucket_h,
                                 horiz_align, font_name, pixels, tw, th);
    }
    if (!ok || tw == 0u || th == 0u) return nullptr;
    auto th_r = backend.create_texture_rgba8(tw, th, pixels);
    if (!th_r) return nullptr;
    const size_t entry_bytes = static_cast<size_t>(tw) * static_cast<size_t>(th) * 4u;
    const bool is_alpha_variant = rta.has_alpha;
    text_tex_bytes_ += entry_bytes;
    if (is_alpha_variant) ++alpha_text_tex_count_;
    auto [it, _] = text_textures_.emplace(
        key, TextTextureEntry{th_r.value(), tw, th, entry_bytes, current_frame_idx_,
                              is_alpha_variant});
    const TextTextureEntry* inserted = &it->second;
    evict_text_textures_if_needed(backend, &key);
    if (out_baked_rgb) *out_baked_rgb = baked_rgb;
    return inserted;
}

const PlayerFrameRenderer::CubismMethodCache& PlayerFrameRenderer::lookup_cubism_methods(
    proscenia_script_host_t* host, proscenia_vm_class_t ccls) {
    if (auto it = cubism_mcache_.find(ccls); it != cubism_mcache_.end()) {
        return it->second;
    }
    CubismMethodCache mc{};
    mc.probed = true;
    auto fm = [&](const char* name, proscenia_vm_method_t& out_m) {
        proscenia_vm_method_t mm = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_method(host, ccls, name, 0u, &mm) == PROSCENIA_SCRIPT_OK) {
            out_m = mm;
        }
    };
    fm("get_Mesh", mc.get_mesh);
    fm("get_MainTexture", mc.get_main_tex);
    fm("get_Opacity", mc.get_opacity);
    fm("get_Color", mc.get_color);
    fm("get_MultiplyColor", mc.get_mult_color);
    fm("get_ScreenColor", mc.get_screen_color);
    fm("get_SortingOrder", mc.get_sorting_order);
    fm("get_BlendAdditive", mc.get_blend_add);
    fm("get_MultiplyBlend", mc.get_blend_mult);
    fm("get_IsInverted", mc.get_is_inverted);
    fm("get_Masks", mc.get_masks);
    auto [ins, _] = cubism_mcache_.emplace(ccls, mc);
    return ins->second;
}

namespace {

struct FrameCamInfo {
    const NativeAssetObject* cam = nullptr;
    float depth = 0.0f;
    int32_t culling_mask = -1;
    bool ortho = true;
    float ortho_size = 5.0f;
    float fov_deg = 60.0f;
    float near_clip = 0.1f;
    float far_clip = 1000.0f;
    float cx = 0.0f;
    float cy = 0.0f;
    double pos[3]{0.0, 0.0, 0.0};
    double right[3]{1.0, 0.0, 0.0};
    double up[3]{0.0, 1.0, 0.0};
    double forward[3]{0.0, 0.0, 1.0};

    void world_to_view(double wx, double wy, double wz, double& vx, double& vy,
                       double& vz) const noexcept {
        const double dx = wx - pos[0];
        const double dy = wy - pos[1];
        const double dz = wz - pos[2];
        vx = dx * right[0] + dy * right[1] + dz * right[2];
        vy = dx * up[0] + dy * up[1] + dz * up[2];
        vz = dx * forward[0] + dy * forward[1] + dz * forward[2];
    }
};

inline void norm3_or_fallback(double v[3], double fx, double fy, double fz) noexcept {
    const double n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (n > 1e-9) {
        v[0] /= n;
        v[1] /= n;
        v[2] /= n;
    } else {
        v[0] = fx;
        v[1] = fy;
        v[2] = fz;
    }
}

FrameCamInfo make_frame_cam_info(const NativeAssetObject* c) noexcept {
    FrameCamInfo ci{};
    if (!c) return ci;
    ci.cam = c;
    ci.depth = c->cam_depth;
    ci.culling_mask = c->cam_culling_mask;
    ci.ortho = c->cam_ortho;
    ci.ortho_size = c->cam_ortho_size > 0.01f ? c->cam_ortho_size : 5.0f;
    ci.fov_deg = std::clamp(c->cam_fov > 1.0f ? c->cam_fov : 60.0f, 1.0f, 175.0f);
    ci.near_clip = std::max(0.01f, c->cam_near);
    ci.far_clip = std::max(ci.near_clip + 1.0f, c->cam_far);
    const Mat4d cw = compute_world_mat4d(c->owner_go);
    ci.pos[0] = cw.m[12];
    ci.pos[1] = cw.m[13];
    ci.pos[2] = cw.m[14];
    ci.right[0] = cw.m[0];
    ci.right[1] = cw.m[1];
    ci.right[2] = cw.m[2];
    ci.up[0] = cw.m[4];
    ci.up[1] = cw.m[5];
    ci.up[2] = cw.m[6];
    ci.forward[0] = cw.m[8];
    ci.forward[1] = cw.m[9];
    ci.forward[2] = cw.m[10];
    norm3_or_fallback(ci.right, 1.0, 0.0, 0.0);
    norm3_or_fallback(ci.up, 0.0, 1.0, 0.0);
    norm3_or_fallback(ci.forward, 0.0, 0.0, 1.0);
    ci.cx = static_cast<float>(ci.pos[0]);
    ci.cy = static_cast<float>(ci.pos[1]);
    return ci;
}

std::vector<SceneLightInfo> collect_active_scene_lights(const UnityObjectBridge& bridge) {
    std::vector<SceneLightInfo> active_lights;
    for (const auto& up : bridge.objects()) {
        const auto* go = up.get();
        if (!go || go->class_id != 1 || !is_hierarchy_active(go)) continue;
        for (const auto* l : go->components) {
            if (!l || l->class_id != 108 || !l->enabled || l->light_intensity <= 1e-4f) {
                continue;
            }
            const Mat4d lw = compute_world_mat4d(go);
            double dir[3]{lw.m[8], lw.m[9], lw.m[10]};
            norm3_or_fallback(dir, 0.0, -1.0, 0.0);
            SceneLightInfo li{};
            li.position = Vec3{static_cast<float>(lw.m[12]), static_cast<float>(lw.m[13]),
                               static_cast<float>(lw.m[14])};
            li.direction = Vec3{static_cast<float>(dir[0]), static_cast<float>(dir[1]),
                                static_cast<float>(dir[2])};
            li.color = l->light_color;
            li.intensity = l->light_intensity;
            li.range = l->light_range;
            li.type = l->light_type;
            li.spot_angle_deg = l->light_spot_angle;
            li.inner_spot_angle_deg = l->light_inner_spot_angle;
            li.culling_mask = l->light_culling_mask;
            active_lights.push_back(li);
        }
    }
    return active_lights;
}

struct FrameWorldMeshItem {
    const NativeAssetObject* mr = nullptr;
    const std::vector<Vec3>* positions = nullptr;
    const std::vector<Vec2>* uvs = nullptr;
    const std::vector<Color>* colors = nullptr;
    const std::vector<uint32_t>* indices = nullptr;
    const NativeAssetObject* mat = nullptr;
    const NativeAssetObject* tex = nullptr;
    FrameCamInfo cam{};
    Mat4d world{};
    float opacity = 1.0f;
    int32_t sorting_layer_id = 0;
    int32_t sort_order = 0;
    int32_t tie_id = 0;
    Color color{1.0f, 1.0f, 1.0f, 1.0f};
    Color multiply_color{1.0f, 1.0f, 1.0f, 1.0f};
    Color screen_color{0.0f, 0.0f, 0.0f, 0.0f};
    BlendMode blend = BlendMode::Alpha;
    bool invert_mask = false;
    std::vector<const NativeAssetObject*> mask_gos;
    TextureHandle mask_rt = kNullTextureHandle;
    int32_t stencil_comp = 8; // UnityEngine.Rendering.CompareFunction (8=Always, 3=Equal, 6=NotEqual)
    size_t index_start = 0;
    size_t index_count = 0;
    int32_t cull_mode = 0; // Unity _Cull: 0=Off, 1=Front, 2=Back
    Vec2 uv_scale{1.0f, 1.0f};
    Vec2 uv_offset{0.0f, 0.0f};
    bool repeat_texture = false;
    bool receive_3d_lighting = false;
    uint32_t layer_bit = 1u;
    Color emission_color{0.0f, 0.0f, 0.0f, 0.0f};
};

template <typename EnsureTexFn>
void draw_world_mesh_item(RenderBackend& backend, std::vector<Vertex2D>& mesh_verts,
                          PlayerFrameStats& stats, const EnsureTexFn& ensure_tex,
                          const FrameWorldMeshItem& wm, float target_w, float target_h) {
    if (!wm.positions || !wm.indices || wm.positions->empty() || wm.indices->size() < 3u) return;
    const GpuTextureEntry* te = nullptr;
    if (wm.tex) {
        te = ensure_tex(wm.tex);
        if (!te) return;
    }
    const size_t vc = wm.positions->size();
    const bool has_uv = (wm.uvs && wm.uvs->size() >= vc);
    const bool has_col = (wm.colors && wm.colors->size() >= vc);
    Draw2DOptions opts{};
    opts.blend = wm.blend;
    opts.multiply_color = wm.multiply_color;
    opts.screen_color = wm.screen_color;
    opts.premultiplied_texture = (wm.tex && wm.tex->class_id == 84);
    opts.mask_texture = wm.mask_rt;
    opts.invert_mask = wm.invert_mask;
    opts.repeat_texture = wm.repeat_texture;
    const TextureHandle th = te ? te->handle : kNullTextureHandle;

    const size_t idx_start = std::min(wm.index_start, wm.indices->size());
    const size_t idx_count =
        (wm.index_count > 0u) ? std::min(wm.index_count, wm.indices->size() - idx_start)
                              : (wm.indices->size() - idx_start);
    if (idx_count < 3u) return;

    if (wm.cam.ortho) {
        const double ppu =
            static_cast<double>(target_h) / (2.0 * static_cast<double>(wm.cam.ortho_size));
        mesh_verts.resize(vc);
        for (size_t vi = 0; vi < vc; ++vi) {
            const auto& p = (*wm.positions)[vi];
            double wx = 0.0, wy = 0.0, wz = 0.0;
            wm.world.transform_point(p.x, p.y, p.z, wx, wy, wz);
            double vx = 0.0, vy = 0.0, vz = 0.0;
            wm.cam.world_to_view(wx, wy, wz, vx, vy, vz);
            const float sx = static_cast<float>(target_w * 0.5 + vx * ppu);
            const float sy = static_cast<float>(target_h * 0.5 - vy * ppu);
            const float u = has_uv ? ((*wm.uvs)[vi].x * wm.uv_scale.x + wm.uv_offset.x) : 0.0f;
            const float v =
                has_uv ? (1.0f - ((*wm.uvs)[vi].y * wm.uv_scale.y + wm.uv_offset.y)) : 0.0f;
            const Color vc_col = has_col ? (*wm.colors)[vi] : Color{1.0f, 1.0f, 1.0f, 1.0f};
            mesh_verts[vi] =
                Vertex2D{sx, sy, u, v,
                         Color{wm.color.r * vc_col.r, wm.color.g * vc_col.g,
                               wm.color.b * vc_col.b, wm.color.a * vc_col.a * wm.opacity}};
        }
        const std::span<const uint32_t> idx_span(wm.indices->data() + idx_start, idx_count);
        backend.draw_indexed_triangles_ex(th, mesh_verts, idx_span, opts);
        ++stats.mesh_draws;
        return;
    }

    struct ViewVert {
        double x, y, z;
        float u, v;
        Color c;
    };
    std::vector<ViewVert> vbuf(vc);
    for (size_t vi = 0; vi < vc; ++vi) {
        const auto& p = (*wm.positions)[vi];
        double wx = 0.0, wy = 0.0, wz = 0.0;
        wm.world.transform_point(p.x, p.y, p.z, wx, wy, wz);
        double vx = 0.0, vy = 0.0, vz = 0.0;
        wm.cam.world_to_view(wx, wy, wz, vx, vy, vz);
        const float u = has_uv ? ((*wm.uvs)[vi].x * wm.uv_scale.x + wm.uv_offset.x) : 0.0f;
        const float v =
            has_uv ? (1.0f - ((*wm.uvs)[vi].y * wm.uv_scale.y + wm.uv_offset.y)) : 0.0f;
        const Color vc_col = has_col ? (*wm.colors)[vi] : Color{1.0f, 1.0f, 1.0f, 1.0f};
        vbuf[vi] = ViewVert{
            vx, vy, vz, u, v,
            Color{wm.color.r * vc_col.r, wm.color.g * vc_col.g, wm.color.b * vc_col.b,
                  wm.color.a * vc_col.a * wm.opacity}};
    }

    const double near_z = static_cast<double>(wm.cam.near_clip);
    const double far_z = static_cast<double>(wm.cam.far_clip);
    const double fov_rad = static_cast<double>(wm.cam.fov_deg) * (3.14159265358979323846 / 180.0);
    const double fy = 1.0 / std::tan(fov_rad * 0.5);
    const double aspect =
        static_cast<double>(target_w) / std::max(1.0, static_cast<double>(target_h));
    const double fx = fy / aspect;
    const double half_w = static_cast<double>(target_w) * 0.5;
    const double half_h = static_cast<double>(target_h) * 0.5;

    auto interp_vv = [](const ViewVert& a, const ViewVert& b, double t) noexcept -> ViewVert {
        const float ft = static_cast<float>(t);
        const float om = 1.0f - ft;
        return ViewVert{a.x + (b.x - a.x) * t,
                        a.y + (b.y - a.y) * t,
                        a.z + (b.z - a.z) * t,
                        a.u * om + b.u * ft,
                        a.v * om + b.v * ft,
                        Color{a.c.r * om + b.c.r * ft, a.c.g * om + b.c.g * ft,
                              a.c.b * om + b.c.b * ft, a.c.a * om + b.c.a * ft}};
    };
    auto project_vv = [&](const ViewVert& vv) noexcept -> Vertex2D {
        const double inv_z = 1.0 / std::max(near_z, vv.z);
        const float sx = static_cast<float>(half_w * (1.0 + vv.x * fx * inv_z));
        const float sy = static_cast<float>(half_h * (1.0 - vv.y * fy * inv_z));
        return Vertex2D{sx, sy, vv.u, vv.v, vv.c};
    };

    struct ProjTri {
        double depth;
        Vertex2D v[3];
    };
    std::vector<ProjTri> tris;
    const size_t ic_end = idx_start + idx_count;
    tris.reserve(idx_count / 3u);
    for (size_t ti = idx_start; ti + 2u < ic_end; ti += 3u) {
        const uint32_t i0 = (*wm.indices)[ti];
        const uint32_t i1 = (*wm.indices)[ti + 1u];
        const uint32_t i2 = (*wm.indices)[ti + 2u];
        if (i0 >= vc || i1 >= vc || i2 >= vc) continue;
        const ViewVert in_v[3]{vbuf[i0], vbuf[i1], vbuf[i2]};
        if (in_v[0].z > far_z && in_v[1].z > far_z && in_v[2].z > far_z) continue;
        ViewVert poly[4];
        size_t poly_n = 0u;
        for (size_t e = 0; e < 3u; ++e) {
            const ViewVert& cur = in_v[e];
            const ViewVert& nxt = in_v[(e + 1u) % 3u];
            const bool cur_in = (cur.z >= near_z);
            const bool nxt_in = (nxt.z >= near_z);
            if (cur_in) poly[poly_n++] = cur;
            if (cur_in != nxt_in) {
                const double denom = nxt.z - cur.z;
                const double t = (std::fabs(denom) > 1e-9) ? ((near_z - cur.z) / denom) : 0.0;
                poly[poly_n++] = interp_vv(cur, nxt, std::clamp(t, 0.0, 1.0));
            }
        }
        if (poly_n < 3u) continue;
        for (size_t k = 1u; k + 1u < poly_n; ++k) {
            const double cz = (poly[0].z + poly[k].z + poly[k + 1u].z) / 3.0;
            tris.push_back(ProjTri{cz, {project_vv(poly[0]), project_vv(poly[k]),
                                        project_vv(poly[k + 1u])}});
        }
    }
    if (tris.empty()) return;
    std::sort(tris.begin(), tris.end(),
              [](const ProjTri& a, const ProjTri& b) { return a.depth > b.depth; });
    mesh_verts.clear();
    mesh_verts.reserve(tris.size() * 3u);
    std::vector<uint32_t> tri_indices;
    tri_indices.reserve(tris.size() * 3u);
    for (const auto& t : tris) {
        const uint32_t base = static_cast<uint32_t>(mesh_verts.size());
        mesh_verts.push_back(t.v[0]);
        mesh_verts.push_back(t.v[1]);
        mesh_verts.push_back(t.v[2]);
        tri_indices.push_back(base);
        tri_indices.push_back(base + 1u);
        tri_indices.push_back(base + 2u);
    }
    backend.draw_indexed_triangles_ex(th, mesh_verts, tri_indices, opts);
    ++stats.mesh_draws;
}

bool is_world_mesh_in_frustum(const FrameWorldMeshItem& wm, float target_w,
                              float target_h) noexcept {
    if (!wm.positions || wm.positions->empty()) return false;
    double min_vx = 1e30, max_vx = -1e30;
    double min_vy = 1e30, max_vy = -1e30;
    double min_vz = 1e30, max_vz = -1e30;
    for (const auto& p : *wm.positions) {
        double wx = 0.0, wy = 0.0, wz = 0.0;
        wm.world.transform_point(p.x, p.y, p.z, wx, wy, wz);
        double vx = 0.0, vy = 0.0, vz = 0.0;
        wm.cam.world_to_view(wx, wy, wz, vx, vy, vz);
        min_vx = std::min(min_vx, vx);
        max_vx = std::max(max_vx, vx);
        min_vy = std::min(min_vy, vy);
        max_vy = std::max(max_vy, vy);
        min_vz = std::min(min_vz, vz);
        max_vz = std::max(max_vz, vz);
    }
    const double near_z = static_cast<double>(wm.cam.near_clip);
    const double far_z = static_cast<double>(wm.cam.far_clip);
    if (max_vz <= near_z || min_vz >= far_z) return false;
    if (wm.cam.ortho) {
        const double half_h = static_cast<double>(std::max(0.01f, wm.cam.ortho_size)) * 1.1;
        const double aspect =
            static_cast<double>(target_w) / std::max(1.0, static_cast<double>(target_h));
        const double half_w = half_h * aspect;
        return max_vx >= -half_w && min_vx <= half_w && max_vy >= -half_h && min_vy <= half_h;
    }
    const double fov_rad = static_cast<double>(wm.cam.fov_deg) * (3.14159265358979323846 / 180.0);
    const double tan_half_y = std::tan(fov_rad * 0.5) * 1.1;
    const double aspect =
        static_cast<double>(target_w) / std::max(1.0, static_cast<double>(target_h));
    const double tan_half_x = tan_half_y * aspect;
    const double z_far = std::max(near_z, max_vz);
    const double x_bound = z_far * tan_half_x;
    const double y_bound = z_far * tan_half_y;
    return max_vx >= -x_bound && min_vx <= x_bound && max_vy >= -y_bound && min_vy <= y_bound;
}

template <typename EnsureTexFn>
void draw_perspective_mesh_items(RenderBackend& backend, std::vector<Vertex2D>& mesh_verts,
                                 PlayerFrameStats& stats, const EnsureTexFn& ensure_tex,
                                 const std::vector<SceneLightInfo>& active_lights,
                                 const std::vector<const FrameWorldMeshItem*>& items,
                                 float target_w, float target_h) {
    if (items.empty()) return;
    const FrameCamInfo& cam = items.front()->cam;
    struct UnifiedPerspTri {
        double depth;
        TextureHandle tex;
        BlendMode blend;
        bool premult;
        bool repeat_tex;
        Color mult_col;
        Color scr_col;
        Vertex2D v[3];
    };
    struct ViewVert {
        double x, y, z;
        double wx, wy, wz;
        float u, v;
        Color c;
    };
    std::vector<UnifiedPerspTri> utris;
    const double near_z = static_cast<double>(cam.near_clip);
    const double far_z = static_cast<double>(cam.far_clip);
    const double fov_rad = static_cast<double>(cam.fov_deg) * (3.14159265358979323846 / 180.0);
    const double fy = 1.0 / std::tan(fov_rad * 0.5);
    const double aspect =
        static_cast<double>(target_w) / std::max(1.0, static_cast<double>(target_h));
    const double fx = fy / aspect;
    const double half_w = static_cast<double>(target_w) * 0.5;
    const double half_h = static_cast<double>(target_h) * 0.5;
    auto interp_vv = [](const ViewVert& a, const ViewVert& b, double t) noexcept -> ViewVert {
        const float ft = static_cast<float>(t);
        const float om = 1.0f - ft;
        return ViewVert{a.x + (b.x - a.x) * t,
                        a.y + (b.y - a.y) * t,
                        a.z + (b.z - a.z) * t,
                        a.wx + (b.wx - a.wx) * t,
                        a.wy + (b.wy - a.wy) * t,
                        a.wz + (b.wz - a.wz) * t,
                        a.u * om + b.u * ft,
                        a.v * om + b.v * ft,
                        Color{a.c.r * om + b.c.r * ft, a.c.g * om + b.c.g * ft,
                              a.c.b * om + b.c.b * ft, a.c.a * om + b.c.a * ft}};
    };
    auto bary_vv = [](const ViewVert& a, const ViewVert& b, const ViewVert& c, double w1,
                      double w2) noexcept -> ViewVert {
        const double w0 = 1.0 - w1 - w2;
        const float f0 = static_cast<float>(w0);
        const float f1 = static_cast<float>(w1);
        const float f2 = static_cast<float>(w2);
        return ViewVert{
            a.x * w0 + b.x * w1 + c.x * w2,   a.y * w0 + b.y * w1 + c.y * w2,
            a.z * w0 + b.z * w1 + c.z * w2,   a.wx * w0 + b.wx * w1 + c.wx * w2,
            a.wy * w0 + b.wy * w1 + c.wy * w2, a.wz * w0 + b.wz * w1 + c.wz * w2,
            a.u * f0 + b.u * f1 + c.u * f2,   a.v * f0 + b.v * f1 + c.v * f2,
            Color{a.c.r * f0 + b.c.r * f1 + c.c.r * f2, a.c.g * f0 + b.c.g * f1 + c.c.g * f2,
                  a.c.b * f0 + b.c.b * f1 + c.c.b * f2, a.c.a * f0 + b.c.a * f1 + c.c.a * f2}};
    };
    auto project_vv = [&](const ViewVert& vv) noexcept -> Vertex2D {
        const double inv_z = 1.0 / std::max(near_z, vv.z);
        const float sx = static_cast<float>(half_w * (1.0 + vv.x * fx * inv_z));
        const float sy = static_cast<float>(half_h * (1.0 - vv.y * fy * inv_z));
        return Vertex2D{sx, sy, vv.u, vv.v, vv.c};
    };
    std::vector<ViewVert> vbuf;
    for (const FrameWorldMeshItem* wm_ptr : items) {
        if (!wm_ptr) continue;
        const auto& wm = *wm_ptr;
        if (!wm.positions || !wm.indices || wm.positions->empty() || wm.indices->size() < 3u) {
            continue;
        }
        const size_t idx_start = std::min(wm.index_start, wm.indices->size());
        const size_t idx_count =
            (wm.index_count > 0u) ? std::min(wm.index_count, wm.indices->size() - idx_start)
                                  : (wm.indices->size() - idx_start);
        if (idx_count < 3u) continue;
        if (!is_world_mesh_in_frustum(wm, target_w, target_h)) continue;
        const GpuTextureEntry* te = nullptr;
        if (wm.tex) {
            te = ensure_tex(wm.tex);
            if (!te) continue;
        }
        const TextureHandle th = te ? te->handle : kNullTextureHandle;
        const bool premult = (wm.tex && wm.tex->class_id == 84);
        const size_t vc = wm.positions->size();
        const bool has_uv = (wm.uvs && wm.uvs->size() >= vc);
        const bool has_col = (wm.colors && wm.colors->size() >= vc);
        vbuf.resize(vc);
        for (size_t vi = 0; vi < vc; ++vi) {
            const auto& p = (*wm.positions)[vi];
            double wx = 0.0, wy = 0.0, wz = 0.0;
            wm.world.transform_point(p.x, p.y, p.z, wx, wy, wz);
            double vx = 0.0, vy = 0.0, vz = 0.0;
            cam.world_to_view(wx, wy, wz, vx, vy, vz);
            const float u = has_uv ? ((*wm.uvs)[vi].x * wm.uv_scale.x + wm.uv_offset.x) : 0.0f;
            const float v =
                has_uv ? (1.0f - ((*wm.uvs)[vi].y * wm.uv_scale.y + wm.uv_offset.y)) : 0.0f;
            const Color vc_col = has_col ? (*wm.colors)[vi] : Color{1.0f, 1.0f, 1.0f, 1.0f};
            vbuf[vi] = ViewVert{
                vx, vy, vz, wx, wy, wz, u, v,
                Color{wm.color.r * vc_col.r, wm.color.g * vc_col.g, wm.color.b * vc_col.b,
                      wm.color.a * vc_col.a * wm.opacity}};
        }
        const bool do_cull = (wm.mr != nullptr && (wm.cull_mode == 1 || wm.cull_mode == 2));
        const bool do_lit = (wm.receive_3d_lighting && !active_lights.empty());
        double det_sign = 1.0;
        if (do_cull) {
            const auto& m = wm.world.m;
            const double det = m[0] * (m[5] * m[10] - m[9] * m[6]) -
                               m[4] * (m[1] * m[10] - m[9] * m[2]) +
                               m[8] * (m[1] * m[6] - m[5] * m[2]);
            if (det < 0.0) det_sign = -1.0;
        }
        const size_t ic_end = idx_start + idx_count;
        for (size_t ti = idx_start; ti + 2u < ic_end; ti += 3u) {
            const uint32_t i0 = (*wm.indices)[ti];
            const uint32_t i1 = (*wm.indices)[ti + 1u];
            const uint32_t i2 = (*wm.indices)[ti + 2u];
            if (i0 >= vc || i1 >= vc || i2 >= vc) continue;
            const ViewVert& a = vbuf[i0];
            const ViewVert& b = vbuf[i1];
            const ViewVert& c = vbuf[i2];
            if (a.z > far_z && b.z > far_z && c.z > far_z) continue;
            if (a.z < near_z && b.z < near_z && c.z < near_z) continue;

            if (do_cull) {
                const double e1x = b.x - a.x, e1y = b.y - a.y, e1z = b.z - a.z;
                const double e2x = c.x - a.x, e2y = c.y - a.y, e2z = c.z - a.z;
                const double vnx = (e1y * e2z - e1z * e2y) * det_sign;
                const double vny = (e1z * e2x - e1x * e2z) * det_sign;
                const double vnz = (e1x * e2y - e1y * e2x) * det_sign;
                const double facing = vnx * a.x + vny * a.y + vnz * a.z;
                if (wm.cull_mode == 2 && facing > 1e-6) continue;
                if (wm.cull_mode == 1 && facing < -1e-6) continue;
            }

            const double we1x = b.wx - a.wx, we1y = b.wy - a.wy, we1z = b.wz - a.wz;
            const double we2x = c.wx - a.wx, we2y = c.wy - a.wy, we2z = c.wz - a.wz;
            double wnx = we1y * we2z - we1z * we2y;
            double wny = we1z * we2x - we1x * we2z;
            double wnz = we1x * we2y - we1y * we2x;
            const double wn_len = std::sqrt(wnx * wnx + wny * wny + wnz * wnz);
            if (wn_len > 1e-9) {
                wnx /= wn_len;
                wny /= wn_len;
                wnz /= wn_len;
            } else {
                wnx = 0.0;
                wny = 1.0;
                wnz = 0.0;
            }
            const double cx_w = (a.wx + b.wx + c.wx) / 3.0;
            const double cy_w = (a.wy + b.wy + c.wy) / 3.0;
            const double cz_w = (a.wz + b.wz + c.wz) / 3.0;
            const double to_cam_dot = wnx * (cam.pos[0] - cx_w) + wny * (cam.pos[1] - cy_w) +
                                      wnz * (cam.pos[2] - cz_w);
            if (to_cam_dot < 0.0) {
                wnx = -wnx;
                wny = -wny;
                wnz = -wnz;
            }
            const Vec3 face_n{static_cast<float>(wnx), static_cast<float>(wny),
                              static_cast<float>(wnz)};
            const bool is_floor_face =
                (std::fabs(wny) > 0.92 && ((a.y + b.y + c.y) / 3.0) < -0.1);

            auto edge_len = [](const ViewVert& p, const ViewVert& q) noexcept -> double {
                const double dx = q.x - p.x, dy = q.y - p.y, dz = q.z - p.z;
                return std::sqrt(dx * dx + dy * dy + dz * dz);
            };
            const double max_edge = std::max({edge_len(a, b), edge_len(b, c), edge_len(c, a)});
            const uint32_t subdiv =
                (wm.mr != nullptr) ? compute_persp_subdiv_steps(max_edge) : 1u;

            auto emit_sub_tri = [&](const ViewVert& s0, const ViewVert& s1, const ViewVert& s2) {
                if (s0.z > far_z && s1.z > far_z && s2.z > far_z) return;
                if (s0.z < near_z && s1.z < near_z && s2.z < near_z) return;
                const ViewVert in_v[3]{s0, s1, s2};
                ViewVert poly[4];
                size_t poly_n = 0u;
                for (size_t e = 0; e < 3u; ++e) {
                    const ViewVert& cur = in_v[e];
                    const ViewVert& nxt = in_v[(e + 1u) % 3u];
                    const bool cur_in = (cur.z >= near_z);
                    const bool nxt_in = (nxt.z >= near_z);
                    if (cur_in) poly[poly_n++] = cur;
                    if (cur_in != nxt_in) {
                        const double denom = nxt.z - cur.z;
                        const double t =
                            (std::fabs(denom) > 1e-9) ? ((near_z - cur.z) / denom) : 0.0;
                        poly[poly_n++] = interp_vv(cur, nxt, std::clamp(t, 0.0, 1.0));
                    }
                }
                if (poly_n < 3u) return;
                if (do_lit) {
                    for (size_t pi = 0; pi < poly_n; ++pi) {
                        const Color lit = evaluate_persp_lit_shading(
                            Vec3{static_cast<float>(poly[pi].wx), static_cast<float>(poly[pi].wy),
                                 static_cast<float>(poly[pi].wz)},
                            face_n, wm.layer_bit, active_lights, wm.emission_color);
                        poly[pi].c.r *= lit.r;
                        poly[pi].c.g *= lit.g;
                        poly[pi].c.b *= lit.b;
                    }
                }
                for (size_t k = 1u; k + 1u < poly_n; ++k) {
                    const Vertex2D p0 = project_vv(poly[0]);
                    const Vertex2D p1 = project_vv(poly[k]);
                    const Vertex2D p2 = project_vv(poly[k + 1u]);
                    if (do_cull) {
                        const double cross2d =
                            static_cast<double>(p1.x - p0.x) * static_cast<double>(p2.y - p0.y) -
                            static_cast<double>(p1.y - p0.y) * static_cast<double>(p2.x - p0.x);
                        if (wm.cull_mode == 2 && cross2d * det_sign < 0.0) continue;
                        if (wm.cull_mode == 1 && cross2d * det_sign > 0.0) continue;
                    }
                    const double depth =
                        is_floor_face ? std::max({poly[0].z, poly[k].z, poly[k + 1u].z})
                                      : ((poly[0].z + poly[k].z + poly[k + 1u].z) / 3.0);
                    utris.push_back(UnifiedPerspTri{depth, th, wm.blend, premult, wm.repeat_texture,
                                                    wm.multiply_color, wm.screen_color,
                                                    {p0, p1, p2}});
                }
            };

            if (subdiv <= 1u) {
                emit_sub_tri(a, b, c);
            } else {
                const double inv_n = 1.0 / static_cast<double>(subdiv);
                for (uint32_t si = 0u; si < subdiv; ++si) {
                    for (uint32_t sj = 0u; sj < subdiv - si; ++sj) {
                        const ViewVert g00 =
                            bary_vv(a, b, c, static_cast<double>(si) * inv_n,
                                    static_cast<double>(sj) * inv_n);
                        const ViewVert g10 =
                            bary_vv(a, b, c, static_cast<double>(si + 1u) * inv_n,
                                    static_cast<double>(sj) * inv_n);
                        const ViewVert g01 =
                            bary_vv(a, b, c, static_cast<double>(si) * inv_n,
                                    static_cast<double>(sj + 1u) * inv_n);
                        emit_sub_tri(g00, g10, g01);
                        if (si + sj + 1u < subdiv) {
                            const ViewVert g11 =
                                bary_vv(a, b, c, static_cast<double>(si + 1u) * inv_n,
                                        static_cast<double>(sj + 1u) * inv_n);
                            emit_sub_tri(g10, g11, g01);
                        }
                    }
                }
            }
        }
    }
    if (utris.empty()) return;
    std::stable_sort(utris.begin(), utris.end(),
                     [](const UnifiedPerspTri& a, const UnifiedPerspTri& b) {
                         return a.depth > b.depth;
                     });
    auto same_run = [](const UnifiedPerspTri& a, const UnifiedPerspTri& b) noexcept -> bool {
        return a.tex == b.tex && a.blend == b.blend && a.premult == b.premult &&
               a.repeat_tex == b.repeat_tex &&
               std::fabs(a.mult_col.r - b.mult_col.r) < 1e-4f &&
               std::fabs(a.mult_col.g - b.mult_col.g) < 1e-4f &&
               std::fabs(a.mult_col.b - b.mult_col.b) < 1e-4f &&
               std::fabs(a.mult_col.a - b.mult_col.a) < 1e-4f &&
               std::fabs(a.scr_col.r - b.scr_col.r) < 1e-4f &&
               std::fabs(a.scr_col.g - b.scr_col.g) < 1e-4f &&
               std::fabs(a.scr_col.b - b.scr_col.b) < 1e-4f &&
               std::fabs(a.scr_col.a - b.scr_col.a) < 1e-4f;
    };
    std::vector<uint32_t> batch_idx;
    size_t r0 = 0u;
    while (r0 < utris.size()) {
        size_t r1 = r0 + 1u;
        while (r1 < utris.size() && same_run(utris[r0], utris[r1])) ++r1;
        mesh_verts.clear();
        batch_idx.clear();
        mesh_verts.reserve((r1 - r0) * 3u);
        batch_idx.reserve((r1 - r0) * 3u);
        for (size_t k = r0; k < r1; ++k) {
            const uint32_t base = static_cast<uint32_t>(mesh_verts.size());
            mesh_verts.push_back(utris[k].v[0]);
            mesh_verts.push_back(utris[k].v[1]);
            mesh_verts.push_back(utris[k].v[2]);
            batch_idx.push_back(base);
            batch_idx.push_back(base + 1u);
            batch_idx.push_back(base + 2u);
        }
        Draw2DOptions opts{};
        opts.blend = utris[r0].blend;
        opts.multiply_color = utris[r0].mult_col;
        opts.screen_color = utris[r0].scr_col;
        opts.premultiplied_texture = utris[r0].premult;
        opts.repeat_texture = utris[r0].repeat_tex;
        backend.draw_indexed_triangles_ex(utris[r0].tex, mesh_verts, batch_idx, opts);
        ++stats.mesh_draws;
        r0 = r1;
    }
}

// Built-in Unity shaders that control alpha via _Color.a (or texture alpha only) never read
// an _Opacity float; materials switched to these shaders in the Unity Editor can retain stale
// serialized _Opacity values (e.g. 0.47) that real Unity ignores.
bool material_ignores_opacity_prop(const NativeAssetObject* mat) noexcept {
    if (!mat || mat->mat_shader_name.empty()) return false;
    const std::string slow = to_lower_ascii(mat->mat_shader_name);
    return slow == "unlit/transparent" || slow == "unlit/texture" || slow == "unlit/color" ||
           slow == "sprites/default" || slow == "standard";
}

// Apply material _MainTex_ST (mainTextureScale/mainTextureOffset, in Unity bottom-up UV space)
// to a top-down Sprite UV rectangle (matching the RawImage UV ST path).
void apply_sprite_material_tex_st(const UnityObjectBridge& bridge, const NativeAssetObject* sr,
                                  Rect& uv) {
    const NativeAssetObject* mat = sr ? bridge.get_renderer_material(sr) : nullptr;
    if (!mat) return;
    Vec2 st_scale{1.0f, 1.0f};
    Vec2 st_offset{0.0f, 0.0f};
    if (!bridge.get_material_tex_st(mat, "_MainTex", st_scale, st_offset)) return;
    const float v_bu_min = 1.0f - (uv.y + uv.height) + uv.height * st_offset.y;
    const float new_h = uv.height * st_scale.y;
    uv.x = uv.x + uv.width * st_offset.x;
    uv.width = uv.width * st_scale.x;
    uv.y = 1.0f - (v_bu_min + new_h);
    uv.height = new_h;
}

void resolve_sprite_renderer_draw_options(const UnityObjectBridge& bridge,
                                          const NativeAssetObject* sr, const NativeAssetObject* sp,
                                          const GpuTextureEntry* te, TextureHandle sprite_mask_rt,
                                          bool allow_sprite_mask, Draw2DOptions& out_opts,
                                          Color& out_tint) {
    out_opts = Draw2DOptions{};
    out_tint = sr ? sr->sr_color : Color{1.0f, 1.0f, 1.0f, 1.0f};
    const NativeAssetObject* mat = sr ? bridge.get_renderer_material(sr) : nullptr;
    if (mat) {
        if (mat->mat_has_explicit_blend && mat->mat_blend_mode != 0) {
            if (mat->mat_blend_mode == 1) out_opts.blend = BlendMode::Additive;
            else if (mat->mat_blend_mode == 2) out_opts.blend = BlendMode::Multiply;
            else if (mat->mat_blend_mode == 3) out_opts.blend = BlendMode::Screen;
        }
        if (out_opts.blend == BlendMode::Alpha) {
            const std::string mlow = to_lower_ascii(mat->name_utf8);
            const std::string slow = to_lower_ascii(mat->mat_shader_name);
            if (mlow.find("additive") != std::string::npos ||
                slow.find("additive") != std::string::npos) {
                out_opts.blend = BlendMode::Additive;
            } else if (mlow.find("multiply") != std::string::npos ||
                       slow.find("multiply") != std::string::npos) {
                out_opts.blend = BlendMode::Multiply;
            } else if (mlow.find("screen") != std::string::npos ||
                       slow.find("screen") != std::string::npos) {
                out_opts.blend = BlendMode::Screen;
            }
        }
        // RGB24 (TextureFormat == 3) textures carry no alpha channel (decoded A == 255).
        // Custom luminescence / glow / dissolve shaders (e.g. Shader Graphs
        // Iuminescence_dezolve / Iuminescence_Silhouette) derive transparency from RGB
        // luminance over black (0,0,0) surroundings; blending additively keeps black regions
        // transparent instead of overwriting the scene with opaque black.
        const int32_t tex_fmt =
            (te && te->unity_format != 0)
                ? te->unity_format
                : ((sp && sp->sprite_texture) ? sp->sprite_texture->tex_unity_format : 0);
        if (out_opts.blend == BlendMode::Alpha && tex_fmt == 3) {
            const std::string mlow = to_lower_ascii(mat->name_utf8);
            const std::string slow = to_lower_ascii(mat->mat_shader_name);
            const auto has_glow_kw = [](const std::string& s) noexcept {
                return s.find("luminescence") != std::string::npos ||
                       s.find("iuminescence") != std::string::npos ||
                       s.find("glow") != std::string::npos ||
                       s.find("bloom") != std::string::npos ||
                       s.find("flare") != std::string::npos ||
                       s.find("dissolve") != std::string::npos ||
                       s.find("dezolve") != std::string::npos ||
                       s.find("emission") != std::string::npos ||
                       s.find("aura") != std::string::npos;
            };
            const bool is_custom_tick_shader =
                slow.starts_with("shader graphs/") &&
                bridge.get_material_float(mat, "_Tick").has_value();
            if (has_glow_kw(mlow) || has_glow_kw(slow) || is_custom_tick_shader) {
                out_opts.blend = BlendMode::Additive;
            }
        }
        if (out_opts.blend == BlendMode::Multiply) {
            if (auto mc = bridge.get_renderer_color(sr, "_Color"); mc && mc->a > 0.01f) {
                out_tint.r *= mc->r;
                out_tint.g *= mc->g;
                out_tint.b *= mc->b;
                out_tint.a *= mc->a;
            }
        }
    }
    if (allow_sprite_mask && sprite_mask_rt != kNullTextureHandle && sr &&
        (sr->sr_mask_interaction == 1 || sr->sr_mask_interaction == 2)) {
        out_opts.mask_texture = sprite_mask_rt;
        out_opts.invert_mask = (sr->sr_mask_interaction == 2);
    }
}

void submit_ortho_sprite_quad(RenderBackend& backend, TextureHandle tex_handle, const Rect& rect,
                              const Rect& uv, const Color& tint, float rotation_rad,
                              const Draw2DOptions& sopts) {
    if (sopts.blend == BlendMode::Alpha && sopts.mask_texture == kNullTextureHandle) {
        backend.draw_quad(QuadDrawCmd{tex_handle, rect, uv, tint, rotation_rad});
        return;
    }
    const float x0 = rect.x;
    const float y0 = rect.y;
    const float x1 = rect.x + rect.width;
    const float y1 = rect.y + rect.height;
    const float u0 = uv.x;
    const float v0 = uv.y;
    const float u1 = uv.x + uv.width;
    const float v1 = uv.y + uv.height;
    float px[4]{x0, x1, x1, x0};
    float py[4]{y0, y0, y1, y1};
    if (std::fabs(rotation_rad) > 1e-6f) {
        const float cx = (x0 + x1) * 0.5f;
        const float cy = (y0 + y1) * 0.5f;
        const float cs = std::cos(rotation_rad);
        const float sn = std::sin(rotation_rad);
        for (int i = 0; i < 4; ++i) {
            const float dx = px[i] - cx;
            const float dy = py[i] - cy;
            px[i] = cx + dx * cs - dy * sn;
            py[i] = cy + dx * sn + dy * cs;
        }
    }
    const std::array<Vertex2D, 4> qv{
        Vertex2D{px[0], py[0], u0, v0, tint},
        Vertex2D{px[1], py[1], u1, v0, tint},
        Vertex2D{px[2], py[2], u1, v1, tint},
        Vertex2D{px[3], py[3], u0, v1, tint},
    };
    static constexpr std::array<uint32_t, 6> kQuadIdx{0u, 1u, 2u, 0u, 2u, 3u};
    backend.draw_indexed_triangles_ex(tex_handle, qv, kQuadIdx, sopts);
}

} // namespace

PlayerFrameStats PlayerFrameRenderer::render_frame(RenderBackend& backend,
                                                   proscenia_script_host_t* host, float vw,
                                                   float vh, uint32_t rt_w, uint32_t rt_h,
                                                   int frame_idx, int64_t total_ms,
                                                   std::vector<UiHitEntry>& out_ui_hits,
                                                   const PlayerFrameDiag& diag,
                                                   const std::function<void()>& on_begin_scene_pass) {
    PlayerFrameStats stats{};
    out_ui_hits.clear();
    current_frame_idx_ = frame_idx;
    last_rt_w_ = rt_w;
    last_rt_h_ = rt_h;

    // 1. Collect active cameras (for world-space MeshRenderer, SpriteRenderer, & targetTexture).
    using CamInfo = FrameCamInfo;
    using WorldMeshItem = FrameWorldMeshItem;
    std::vector<CamInfo> active_cams;
    for (const auto& up : bridge_.objects()) {
        const auto* c = up.get();
        if (!c || c->class_id != 20 || !c->enabled || !is_hierarchy_active(c->owner_go)) continue;
        active_cams.push_back(make_frame_cam_info(c));
    }

    // 1b. Collect active 3D Light components (class_id == 108) for perspective URP Lit shading.
    std::vector<SceneLightInfo> active_lights = collect_active_scene_lights(bridge_);

    // 2. Collect world-space 2D MeshRenderers (Live2D Cubism / Spine) and immediate Graphics.DrawMesh.

    auto query_cubism_drawable = [&](const NativeAssetObject* go,
                                     const NativeAssetObject*& out_mesh,
                                     const NativeAssetObject*& out_tex,
                                     std::optional<float>& out_opacity,
                                     std::optional<Color>& out_color, Color& out_multiply,
                                     Color& out_screen, std::optional<int32_t>& out_blend,
                                     std::optional<int32_t>& out_sort, bool& out_invert_mask,
                                     std::vector<const NativeAssetObject*>& out_masks) {
        if (!go || !host || !host->vtable || !host->vtable->resolve_handle ||
            !host->vtable->get_object_class || !host->vtable->find_method ||
            !host->vtable->invoke_method || !host->vtable->get_field_ptr) {
            return;
        }
        char eb[128] = {};
        proscenia_error_buf_t e{eb, sizeof(eb)};
        for (const auto* cc : go->components) {
            if (!cc || cc->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
            const bool is_rend =
                (cc->script_full_name.find("CubismRenderer") != std::string::npos);
            const bool is_draw =
                (cc->script_full_name.find("CubismDrawable") != std::string::npos);
            if (!is_rend && !is_draw) continue;
            proscenia_vm_object_t co = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t ccls = PROSCENIA_VM_HANDLE_NULL;
            if (host->vtable->resolve_handle(host, cc->gc_handle, &co) != PROSCENIA_SCRIPT_OK ||
                !co ||
                host->vtable->get_object_class(host, co, &ccls) != PROSCENIA_SCRIPT_OK || !ccls) {
                continue;
            }
            const auto& cm = lookup_cubism_methods(host, ccls);
            auto call_obj_nat = [&](proscenia_vm_method_t mm) -> const NativeAssetObject* {
                if (!mm) return nullptr;
                proscenia_value_t rv{};
                if (host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv, &e) !=
                        PROSCENIA_SCRIPT_OK ||
                    rv.kind != PROSCENIA_VAL_OBJECT || !rv.as.obj) {
                    return nullptr;
                }
                void* cp = nullptr;
                if (host->vtable->get_field_ptr(host, rv.as.obj, "m_CachedPtr", &cp) !=
                        PROSCENIA_SCRIPT_OK ||
                    !cp) {
                    return nullptr;
                }
                return bridge_.find_native(cp);
            };
            auto call_bool = [&](proscenia_vm_method_t mm) -> std::optional<bool> {
                if (!mm) return std::nullopt;
                proscenia_value_t rv{};
                if (host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv, &e) ==
                        PROSCENIA_SCRIPT_OK &&
                    rv.kind == PROSCENIA_VAL_BOOL) {
                    return rv.as.b != 0;
                }
                return std::nullopt;
            };
            auto call_i32 = [&](proscenia_vm_method_t mm) -> std::optional<int32_t> {
                if (!mm) return std::nullopt;
                proscenia_value_t rv{};
                if (host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv, &e) ==
                        PROSCENIA_SCRIPT_OK &&
                    rv.kind == PROSCENIA_VAL_I32) {
                    return rv.as.i32;
                }
                return std::nullopt;
            };
            auto call_f32 = [&](proscenia_vm_method_t mm) -> std::optional<float> {
                if (!mm) return std::nullopt;
                proscenia_value_t rv{};
                if (host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv, &e) ==
                        PROSCENIA_SCRIPT_OK &&
                    rv.kind == PROSCENIA_VAL_F32) {
                    return rv.as.f32;
                }
                return std::nullopt;
            };
            auto call_col = [&](proscenia_vm_method_t mm) -> std::optional<Color> {
                if (!mm) return std::nullopt;
                proscenia_value_t rv{};
                if (host->vtable->invoke_method(host, mm, co, 0u, nullptr, &rv, &e) ==
                        PROSCENIA_SCRIPT_OK &&
                    rv.kind == PROSCENIA_VAL_VEC4) {
                    return Color{rv.as.v4.x, rv.as.v4.y, rv.as.v4.z, rv.as.v4.w};
                }
                return std::nullopt;
            };
            if (is_rend) {
                if (!out_mesh) out_mesh = call_obj_nat(cm.get_mesh);
                if (!out_tex) out_tex = call_obj_nat(cm.get_main_tex);
                if (!out_opacity) out_opacity = call_f32(cm.get_opacity);
                if (!out_color) out_color = call_col(cm.get_color);
                if (auto mc = call_col(cm.get_mult_color)) out_multiply = *mc;
                if (auto sc = call_col(cm.get_screen_color)) out_screen = *sc;
                if (!out_sort) {
                    if (auto so = call_i32(cm.get_sorting_order); so && *so != 0) {
                        out_sort = *so;
                    }
                }
            } else if (is_draw) {
                if (auto dit = cubism_dcache_.find(cc); dit != cubism_dcache_.end()) {
                    if (!out_blend && dit->second.blend > 0) out_blend = dit->second.blend;
                    out_invert_mask = dit->second.invert_mask;
                    out_masks = dit->second.masks;
                } else {
                    CubismDrawStaticCache dc{};
                    if (call_bool(cm.get_blend_add).value_or(false)) dc.blend = 1;
                    else if (call_bool(cm.get_blend_mult).value_or(false)) dc.blend = 2;
                    dc.invert_mask = call_bool(cm.get_is_inverted).value_or(false);
                    if (host->vtable->get_array_data && cm.get_masks) {
                        proscenia_value_t rv{};
                        if (host->vtable->invoke_method(host, cm.get_masks, co, 0u, nullptr, &rv,
                                                        &e) == PROSCENIA_SCRIPT_OK &&
                            rv.kind == PROSCENIA_VAL_OBJECT && rv.as.obj) {
                            const void* adata = nullptr;
                            size_t alen = 0, esz = 0;
                            if (host->vtable->get_array_data(host, rv.as.obj, &adata, &alen,
                                                             &esz) == PROSCENIA_SCRIPT_OK &&
                                adata && alen > 0 && esz == sizeof(uint64_t)) {
                                const auto* objs =
                                    static_cast<const proscenia_vm_object_t*>(adata);
                                for (size_t k = 0; k < alen; ++k) {
                                    if (!objs[k]) continue;
                                    void* cp = nullptr;
                                    if (host->vtable->get_field_ptr(host, objs[k], "m_CachedPtr",
                                                                    &cp) == PROSCENIA_SCRIPT_OK &&
                                        cp) {
                                        if (const auto* dnat = bridge_.find_native(cp)) {
                                            if (dnat->owner_go) dc.masks.push_back(dnat->owner_go);
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (!out_blend && dc.blend > 0) out_blend = dc.blend;
                    out_invert_mask = dc.invert_mask;
                    out_masks = dc.masks;
                    cubism_dcache_.emplace(cc, std::move(dc));
                }
            }
        }
    };

    std::vector<WorldMeshItem> world_meshes;
    for (const auto& up : bridge_.objects()) {
        const auto* mr = up.get();
        if (!mr || mr->class_id != 23 || !mr->renderer_enabled ||
            !is_hierarchy_active(mr->owner_go)) {
            continue;
        }
        const auto* mesh_nat = bridge_.find_mesh_filter_mesh(mr->owner_go);
        const auto* mat = bridge_.get_renderer_material(mr);
        const auto* tex = bridge_.get_renderer_texture(mr, "_MainTex");
        if (!tex) tex = bridge_.get_renderer_texture(mr, "_BaseMap");
        std::optional<float> opt_op =
            material_ignores_opacity_prop(mat) ? std::nullopt
                                               : bridge_.get_renderer_float(mr, "_Opacity");
        std::optional<Color> opt_col = bridge_.get_renderer_color(mr, "_Color");
        if (!opt_col) opt_col = bridge_.get_renderer_color(mr, "_TintColor");
        if (!opt_col) opt_col = bridge_.get_renderer_color(mr, "_BaseColor");
        if (mat) {
            const auto* trans_tex = bridge_.get_material_texture(mat, "_TransitionTex");
            const float trans_prog =
                bridge_.get_material_float(mat, "_TransitionProgress").value_or(0.0f);
            if (trans_tex && (trans_tex->class_id == 28 || trans_tex->class_id == 84) &&
                trans_prog >= 0.5f) {
                tex = trans_tex;
            }
        }
        Color mult_col =
            bridge_.get_renderer_color(mr, "_MultiplyColor").value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
        Color scr_col =
            bridge_.get_renderer_color(mr, "_ScreenColor").value_or(Color{0.0f, 0.0f, 0.0f, 0.0f});
        std::optional<int32_t> opt_blend;
        std::optional<int32_t> opt_sort;
        bool invert_mask = false;
        std::vector<const NativeAssetObject*> mask_gos;
        query_cubism_drawable(mr->owner_go, mesh_nat, tex, opt_op, opt_col, mult_col, scr_col,
                              opt_blend, opt_sort, invert_mask, mask_gos);
        if (!mesh_nat) continue;
        const auto* md = bridge_.get_mesh_data(mesh_nat);
        if (!md || md->positions.empty() || md->indices.size() < 3u) continue;
        const float opacity = opt_op.value_or(1.0f);
        if (opacity <= 0.005f) continue;
        const std::string mlow = mat ? to_lower_ascii(mat->name_utf8) : "";
        if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos ||
            mlow.find("depthmask") != std::string::npos) {
            continue;
        }
        BlendMode blend = BlendMode::Alpha;
        if (opt_blend.has_value()) {
            if (opt_blend.value() == 1) blend = BlendMode::Additive;
            else if (opt_blend.value() == 2) blend = BlendMode::Multiply;
            else if (opt_blend.value() == 3) blend = BlendMode::Screen;
        } else if (mlow.find("additive") != std::string::npos) {
            blend = BlendMode::Additive;
        } else if (mlow.find("multiply") != std::string::npos) {
            blend = BlendMode::Multiply;
        } else if (mlow.find("screen") != std::string::npos) {
            blend = BlendMode::Screen;
        }
        const uint32_t layer_bit = 1u << (mr->owner_go->layer & 31u);
        std::vector<CamInfo> matched_cams;
        for (const auto& ci : active_cams) {
            if ((static_cast<uint32_t>(ci.culling_mask) & layer_bit) != 0u) {
                matched_cams.push_back(ci);
            }
        }
        if (matched_cams.empty()) {
            CamInfo fallback{};
            bool found_fb = false;
            for (const auto& ci : active_cams) {
                if (ci.ortho && (!found_fb || ci.depth > fallback.depth)) {
                    fallback = ci;
                    found_fb = true;
                }
            }
            if (found_fb) matched_cams.push_back(fallback);
        }
        if (matched_cams.empty()) continue;

        std::sort(mask_gos.begin(), mask_gos.end());
        mask_gos.erase(std::unique(mask_gos.begin(), mask_gos.end()), mask_gos.end());

        const size_t sub_count = md->sub_meshes.empty() ? 1u : md->sub_meshes.size();
        for (size_t si = 0; si < sub_count; ++si) {
            const size_t idx_start = md->sub_meshes.empty() ? 0u : md->sub_meshes[si].first;
            const size_t idx_count =
                md->sub_meshes.empty() ? md->indices.size() : md->sub_meshes[si].second;
            if (idx_count < 3u || idx_start >= md->indices.size()) continue;
            const NativeAssetObject* sub_mat =
                (si < mr->renderer_materials.size() && mr->renderer_materials[si])
                    ? mr->renderer_materials[si]
                    : mat;
            const NativeAssetObject* sub_tex = tex;
            float sub_op = opacity;
            Color sub_col = opt_col.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
            BlendMode sub_blend = blend;
            if (si > 0u && sub_mat != mat) {
                const std::string smlow = sub_mat ? to_lower_ascii(sub_mat->name_utf8) : "";
                if (smlow == "mask" || smlow.find("maskbuffer") != std::string::npos ||
                    smlow.find("depthmask") != std::string::npos) {
                    continue;
                }
                sub_tex = sub_mat ? bridge_.get_material_texture(sub_mat, "_MainTex") : nullptr;
                if (!sub_tex && sub_mat) {
                    sub_tex = bridge_.get_material_texture(sub_mat, "_BaseMap");
                }
                std::optional<Color> sc =
                    sub_mat ? bridge_.get_material_color(sub_mat, "_Color") : std::nullopt;
                if (!sc && sub_mat) sc = bridge_.get_material_color(sub_mat, "_TintColor");
                if (!sc && sub_mat) sc = bridge_.get_material_color(sub_mat, "_BaseColor");
                sub_col = sc.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
                sub_op = (sub_mat && !material_ignores_opacity_prop(sub_mat))
                             ? bridge_.get_material_float(sub_mat, "_Opacity").value_or(1.0f)
                             : 1.0f;
                sub_blend = BlendMode::Alpha;
                if (smlow.find("additive") != std::string::npos) sub_blend = BlendMode::Additive;
                else if (smlow.find("multiply") != std::string::npos) sub_blend = BlendMode::Multiply;
                else if (smlow.find("screen") != std::string::npos) sub_blend = BlendMode::Screen;
            }
            if (sub_col.a * sub_op <= 0.005f) continue;
            const bool sub_has_valid_tex =
                (sub_tex && (sub_tex->class_id == 28 || sub_tex->class_id == 84));
            const int32_t sub_cull =
                sub_mat ? bridge_.get_material_int(sub_mat, "_Cull").value_or(0) : 0;
            const int32_t sub_stencil =
                sub_mat ? bridge_.get_material_int(sub_mat, "_StencilComp").value_or(8) : 8;
            Vec2 uv_scale{1.0f, 1.0f};
            Vec2 uv_offset{0.0f, 0.0f};
            if (sub_mat) {
                if (!bridge_.get_material_tex_st(sub_mat, "_BaseMap", uv_scale, uv_offset)) {
                    (void)bridge_.get_material_tex_st(sub_mat, "_MainTex", uv_scale, uv_offset);
                }
            }
            const bool uv_tiled = (std::fabs(uv_scale.x - 1.0f) > 1e-3f ||
                                   std::fabs(uv_scale.y - 1.0f) > 1e-3f ||
                                   std::fabs(uv_offset.x) > 1e-3f ||
                                   std::fabs(uv_offset.y) > 1e-3f);
            // Apply _ToneIntensity / _ToneTex LUT shading when set on MeshRenderer materials.
            std::optional<float> tone_opt =
                (si == 0u) ? bridge_.get_renderer_float(mr, "_ToneIntensity") : std::nullopt;
            if (!tone_opt && sub_mat) {
                tone_opt = bridge_.get_material_float(sub_mat, "_ToneIntensity");
            }
            if (tone_opt && *tone_opt > 0.001f) {
                const NativeAssetObject* tone_tex =
                    (si == 0u) ? bridge_.get_renderer_texture(mr, "_ToneTex") : nullptr;
                if (!tone_tex && sub_mat) {
                    tone_tex = bridge_.get_material_texture(sub_mat, "_ToneTex");
                }
                sub_col = apply_tone_intensity(sub_col, *tone_opt, resolve_tone_lut_tint(tone_tex));
            }
            const bool is_lit_mat = [&]() -> bool {
                if (!sub_mat || (sub_tex && sub_tex->class_id == 84)) return false;
                if (tone_opt.has_value()) return false;
                const std::string smlow = to_lower_ascii(sub_mat->name_utf8);
                if (smlow.find("unlit") != std::string::npos ||
                    smlow.find("maskabletransparent") != std::string::npos) {
                    return false;
                }
                return bridge_.get_material_float(sub_mat, "_Smoothness").has_value() ||
                       bridge_.get_material_float(sub_mat, "_Glossiness").has_value() ||
                       bridge_.get_material_float(sub_mat, "_Metallic").has_value() ||
                       bridge_.get_material_texture(sub_mat, "_BumpMap") != nullptr ||
                       bridge_.get_material_texture(sub_mat, "_MetallicGlossMap") != nullptr ||
                       bridge_.get_material_float(sub_mat, "_ReceiveShadows").value_or(0.0f) > 0.5f;
            }();
            const Color sub_emissive =
                sub_mat ? bridge_.get_material_color(sub_mat, "_EmissionColor")
                              .value_or(Color{0.0f, 0.0f, 0.0f, 0.0f})
                        : Color{0.0f, 0.0f, 0.0f, 0.0f};
            const Mat4d world_m = compute_world_mat4d(mr->owner_go);
            for (const auto& ci : matched_cams) {
                if (!sub_has_valid_tex && (ci.ortho || !sub_mat)) continue;
                if (ci.cam && ci.cam->cam_target_texture &&
                    sub_tex == ci.cam->cam_target_texture) {
                    continue;
                }
                const bool want_repeat = uv_tiled || !ci.ortho;
                world_meshes.push_back(WorldMeshItem{
                    mr, &md->positions, &md->uvs, &md->colors, &md->indices, sub_mat,
                    sub_has_valid_tex ? sub_tex : nullptr, ci, world_m, sub_op,
                    mr->sorting_layer_id, opt_sort.value_or(mr->sorting_order),
                    mr->instance_id * 16 + static_cast<int32_t>(si), sub_col, mult_col, scr_col,
                    sub_blend, invert_mask, mask_gos, kNullTextureHandle, sub_stencil, idx_start,
                    idx_count, sub_cull, uv_scale, uv_offset, want_repeat,
                    !ci.ortho && is_lit_mat, layer_bit, sub_emissive});
            }
        }
    }

    // 2b. Collect immediate-mode Graphics.DrawMesh calls (e.g. Naninovel TransitionalSpriteRenderer,
    // DicedSpriteCharacter, LayeredCharacter quads).
    std::vector<bridge_detail::ImmediateMeshDraw> imm_draws =
        bridge_detail::drain_immediate_mesh_draws(&bridge_);
    for (size_t ii = 0; ii < imm_draws.size(); ++ii) {
        const auto& im = imm_draws[ii];
        if (im.is_depth_only || im.positions.empty() || im.indices.size() < 3u) continue;
        if (im.tint.a * im.opacity <= 0.005f) continue;
        const std::string mlow = to_lower_ascii(im.mat_name);
        if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos) continue;
        BlendMode blend = BlendMode::Alpha;
        if (mlow.find("additive") != std::string::npos) blend = BlendMode::Additive;
        else if (mlow.find("multiply") != std::string::npos) blend = BlendMode::Multiply;
        else if (mlow.find("screen") != std::string::npos) blend = BlendMode::Screen;

        std::vector<CamInfo> matched_cams;
        if (im.camera) {
            for (const auto& ci : active_cams) {
                if (ci.cam == im.camera) {
                    matched_cams.push_back(ci);
                    break;
                }
            }
        } else {
            const uint32_t layer_bit = 1u << (static_cast<uint32_t>(im.layer) & 31u);
            for (const auto& ci : active_cams) {
                if ((static_cast<uint32_t>(ci.culling_mask) & layer_bit) != 0u) {
                    matched_cams.push_back(ci);
                }
            }
            if (matched_cams.empty()) {
                CamInfo fallback{};
                bool found_fb = false;
                for (const auto& ci : active_cams) {
                    if (ci.cam && ci.cam->cam_target_texture) continue;
                    if (ci.ortho && (!found_fb || ci.depth < fallback.depth)) {
                        fallback = ci;
                        found_fb = true;
                    }
                }
                if (found_fb) matched_cams.push_back(fallback);
            }
            if (matched_cams.empty() && !active_cams.empty()) {
                matched_cams.push_back(active_cams.front());
            }
        }
        if (matched_cams.empty()) continue;

        Mat4d world{};
        for (int k = 0; k < 16; ++k) world.m[k] = static_cast<double>(im.matrix[k]);
        Color imm_tint = im.tint;
        if (im.material) {
            if (auto tone_opt = bridge_.get_material_float(im.material, "_ToneIntensity");
                tone_opt && *tone_opt > 0.001f) {
                const auto* tone_tex = bridge_.get_material_texture(im.material, "_ToneTex");
                imm_tint =
                    apply_tone_intensity(imm_tint, *tone_opt, resolve_tone_lut_tint(tone_tex));
            }
        }
        const uint32_t imm_layer_bit = 1u << (static_cast<uint32_t>(im.layer) & 31u);
        auto push_imm = [&](const CamInfo& ci, const NativeAssetObject* tex_ptr, float extra_a) {
            if (!tex_ptr || (tex_ptr->class_id != 28 && tex_ptr->class_id != 84)) return;
            if (ci.cam && ci.cam->cam_target_texture && tex_ptr == ci.cam->cam_target_texture) {
                return;
            }
            const float eff_op = im.opacity * extra_a;
            if (imm_tint.a * eff_op <= 0.005f) return;
            world_meshes.push_back(WorldMeshItem{
                nullptr, &im.positions, &im.uvs, &im.colors, &im.indices, im.material, tex_ptr,
                ci, world, eff_op, 0, 0, 1000000 + static_cast<int32_t>(ii), imm_tint,
                Color{1.0f, 1.0f, 1.0f, 1.0f}, Color{0.0f, 0.0f, 0.0f, 0.0f}, blend, false, {},
                kNullTextureHandle, im.stencil_comp, 0u, im.indices.size(), 0, Vec2{1.0f, 1.0f},
                Vec2{0.0f, 0.0f}, false, false, imm_layer_bit, Color{0.0f, 0.0f, 0.0f, 0.0f}});
        };
        const float prog = std::clamp(im.trans_progress, 0.0f, 1.0f);
        for (const auto& ci : matched_cams) {
            if (im.trans_tex && prog >= 0.999f) {
                push_imm(ci, im.trans_tex, 1.0f);
            } else if (im.trans_tex && prog > 0.001f) {
                push_imm(ci, im.main_tex, 1.0f - prog);
                push_imm(ci, im.trans_tex, prog);
            } else {
                push_imm(ci, im.main_tex, 1.0f);
            }
        }
    }

    std::stable_sort(world_meshes.begin(), world_meshes.end(),
                     [](const WorldMeshItem& a, const WorldMeshItem& b) {
                         if (std::fabs(a.cam.depth - b.cam.depth) > 1e-4f) {
                             return a.cam.depth < b.cam.depth;
                         }
                         if (a.sorting_layer_id != b.sorting_layer_id) {
                             return a.sorting_layer_id < b.sorting_layer_id;
                         }
                         if (a.sort_order != b.sort_order) {
                             return a.sort_order < b.sort_order;
                         }
                         double avx = 0.0, avy = 0.0, avz = a.world.wz();
                         double bvx = 0.0, bvy = 0.0, bvz = b.world.wz();
                         if (!a.cam.ortho && !b.cam.ortho) {
                             a.cam.world_to_view(a.world.m[12], a.world.m[13], a.world.m[14], avx,
                                                 avy, avz);
                             b.cam.world_to_view(b.world.m[12], b.world.m[13], b.world.m[14], bvx,
                                                 bvy, bvz);
                         }
                         if (std::fabs(avz - bvz) > 1e-6) return avz > bvz;
                         return a.tie_id < b.tie_id;
                     });
    stats.world_meshes = world_meshes.size();

    // 3. Pre-render unique offscreen R8 clipping mask sets in post-order (supports nested masks).
    struct MaskMember {
        const NativeAssetObject* go = nullptr;
        const NativeAssetObject* mesh = nullptr;
        const NativeAssetObject* tex = nullptr;
        float opacity = 1.0f;
        bool invert_mask = false;
        size_t sub_group_idx = static_cast<size_t>(-1);
    };
    struct MaskGroup {
        const NativeAssetObject* cam_obj = nullptr;
        CamInfo cam{};
        std::vector<const NativeAssetObject*> mask_gos;
        std::vector<MaskMember> members;
        TextureHandle rt = kNullTextureHandle;
    };
    std::vector<MaskGroup> mask_groups;
    std::vector<const NativeAssetObject*> mask_stack;
    auto resolve_mask_group = [&](auto&& self, const CamInfo& cam,
                                  const std::vector<const NativeAssetObject*>& gos,
                                  int depth) -> size_t {
        if (gos.empty() || depth > 6) return static_cast<size_t>(-1);
        for (size_t gi = 0; gi < mask_groups.size(); ++gi) {
            if (mask_groups[gi].cam_obj == cam.cam && mask_groups[gi].mask_gos == gos) {
                return gi;
            }
        }
        std::vector<MaskMember> members;
        members.reserve(gos.size());
        for (const auto* mgo : gos) {
            if (!mgo) continue;
            if (std::find(mask_stack.begin(), mask_stack.end(), mgo) != mask_stack.end()) {
                continue;
            }
            const NativeAssetObject* mm_nat = bridge_.find_mesh_filter_mesh(mgo);
            const NativeAssetObject* mtex = nullptr;
            const NativeAssetObject* mmr = nullptr;
            for (const auto* cc : mgo->components) {
                if (cc && cc->class_id == 23) {
                    mmr = cc;
                    break;
                }
            }
            if (mmr) mtex = bridge_.get_renderer_texture(mmr, "_MainTex");
            std::optional<float> dop;
            std::optional<Color> dcol;
            Color dmc{1, 1, 1, 1}, dsc{0, 0, 0, 0};
            std::optional<int32_t> dbm, dso;
            bool dinv = false;
            std::vector<const NativeAssetObject*> dm;
            query_cubism_drawable(mgo, mm_nat, mtex, dop, dcol, dmc, dsc, dbm, dso, dinv, dm);
            if (!mm_nat || !mtex || mtex->class_id != 28) continue;

            MaskMember mem{};
            mem.go = mgo;
            mem.mesh = mm_nat;
            mem.tex = mtex;
            mem.opacity = std::clamp(dop.value_or(1.0f), 0.0f, 1.0f);
            mem.invert_mask = dinv;
            if (!dm.empty() && depth < 6) {
                mask_stack.push_back(mgo);
                mem.sub_group_idx = self(self, cam, dm, depth + 1);
                mask_stack.pop_back();
            }
            members.push_back(mem);
        }
        // Check again in case recursive calls populated an equivalent group.
        for (size_t gi = 0; gi < mask_groups.size(); ++gi) {
            if (mask_groups[gi].cam_obj == cam.cam && mask_groups[gi].mask_gos == gos) {
                return gi;
            }
        }
        const size_t slot = mask_groups.size();
        mask_groups.push_back(MaskGroup{cam.cam, cam, gos, std::move(members), kNullTextureHandle});
        return slot;
    };

    for (auto& wm : world_meshes) {
        if (wm.mask_gos.empty()) continue;
        const size_t slot = resolve_mask_group(resolve_mask_group, wm.cam, wm.mask_gos, 0);
        if (slot != static_cast<size_t>(-1)) {
            wm.mask_rt = static_cast<TextureHandle>(slot + 1u);
        }
    }
    stats.mask_groups = mask_groups.size();
    if (!mask_groups.empty()) {
        while (mask_rt_pool_.size() < mask_groups.size()) {
            mask_rt_pool_.push_back(kNullTextureHandle);
            mask_rt_sizes_.emplace_back(0u, 0u);
        }
        for (size_t gi = 0; gi < mask_groups.size(); ++gi) {
            auto& grp = mask_groups[gi];
            uint32_t mt_w = rt_w;
            uint32_t mt_h = rt_h;
            if (grp.cam.cam && grp.cam.cam->cam_target_texture &&
                grp.cam.cam->cam_target_texture->rt_width > 0 &&
                grp.cam.cam->cam_target_texture->rt_height > 0) {
                mt_w = static_cast<uint32_t>(
                    std::min<int32_t>(grp.cam.cam->cam_target_texture->rt_width,
                                      static_cast<int32_t>(config_.max_rt_dim)));
                mt_h = static_cast<uint32_t>(
                    std::min<int32_t>(grp.cam.cam->cam_target_texture->rt_height,
                                      static_cast<int32_t>(config_.max_rt_dim)));
            }
            if (mask_rt_pool_[gi] == kNullTextureHandle || mask_rt_sizes_[gi].first != mt_w ||
                mask_rt_sizes_[gi].second != mt_h) {
                if (mask_rt_pool_[gi] != kNullTextureHandle) {
                    backend.destroy_texture(mask_rt_pool_[gi]);
                    mask_rt_pool_[gi] = kNullTextureHandle;
                }
                if (auto rtr = backend.create_render_target(mt_w, mt_h, true); rtr) {
                    mask_rt_pool_[gi] = rtr.value();
                    mask_rt_sizes_[gi] = {mt_w, mt_h};
                }
            }
            grp.rt = mask_rt_pool_[gi];
            if (grp.rt == kNullTextureHandle) continue;
            if (!backend.begin_render_target(grp.rt, true, Color{0.0f, 0.0f, 0.0f, 0.0f})) {
                grp.rt = kNullTextureHandle;
                continue;
            }
            const double mvw = static_cast<double>(mt_w);
            const double mvh = static_cast<double>(mt_h);
            const double ppu = mvh / (2.0 * static_cast<double>(grp.cam.ortho_size));
            for (const auto& mem : grp.members) {
                if (!mem.go || !mem.mesh || !mem.tex) continue;
                const auto* mmd = bridge_.get_mesh_data(mem.mesh);
                if (!mmd || mmd->positions.empty() || mmd->indices.size() < 3u) continue;
                const auto* mte = ensure_gpu_texture_obj(backend, mem.tex, -1, frame_idx);
                if (!mte) continue;
                const Mat4d mw = compute_world_mat4d(mem.go);
                const size_t vc = mmd->positions.size();
                const bool has_uv = (mmd->uvs.size() >= vc);
                mesh_verts_.resize(vc);
                for (size_t vi = 0; vi < vc; ++vi) {
                    const auto& p = mmd->positions[vi];
                    double wx = 0.0, wy = 0.0, wz = 0.0;
                    mw.transform_point(p.x, p.y, p.z, wx, wy, wz);
                    const float sx = static_cast<float>(mvw * 0.5 + (wx - grp.cam.cx) * ppu);
                    const float sy = static_cast<float>(mvh * 0.5 - (wy - grp.cam.cy) * ppu);
                    const float u = has_uv ? mmd->uvs[vi].x : 0.0f;
                    const float v = has_uv ? (1.0f - mmd->uvs[vi].y) : 0.0f;
                    mesh_verts_[vi] = Vertex2D{sx, sy, u, v, Color{1.0f, 1.0f, 1.0f, mem.opacity}};
                }
                Draw2DOptions mopts{};
                if (mem.sub_group_idx < gi) {
                    mopts.mask_texture = mask_groups[mem.sub_group_idx].rt;
                    mopts.invert_mask = mem.invert_mask;
                }
                backend.draw_indexed_triangles_ex(mte->handle, mesh_verts_, mmd->indices, mopts);
            }
            backend.end_render_target();
        }
        for (auto& wm : world_meshes) {
            if (wm.mask_rt != kNullTextureHandle) {
                const size_t gi = static_cast<size_t>(wm.mask_rt - 1u);
                wm.mask_rt = (gi < mask_groups.size()) ? mask_groups[gi].rt : kNullTextureHandle;
            }
        }
    }

    // 3a. Pre-render active Unity SpriteMask (class_id == 331) shapes into an offscreen R8 mask RT
    // for world meshes using stencil compare Equal (3 = VisibleInsideMask) or NotEqual (6 = Outside)
    // and world SpriteRenderers with m_MaskInteraction == 1 (VisibleInsideMask) or 2 (OutsideMask).
    bool has_sprite_mask_rt = false;
    {
        bool need_sprite_mask = false;
        CamInfo mask_cam{};
        for (const auto& wm : world_meshes) {
            if (wm.mask_rt == kNullTextureHandle &&
                (wm.stencil_comp == 3 || wm.stencil_comp == 6)) {
                need_sprite_mask = true;
                mask_cam = wm.cam;
                break;
            }
        }
        if (!need_sprite_mask) {
            for (const auto& up : bridge_.objects()) {
                const auto* sr = up.get();
                if (!sr || sr->class_id != 212 || !sr->renderer_enabled || !sr->owner_go ||
                    !is_hierarchy_active(sr->owner_go) || sr->sr_color.a <= 0.01f) {
                    continue;
                }
                if (sr->sr_mask_interaction != 1 && sr->sr_mask_interaction != 2) continue;
                const uint32_t lb = 1u << (static_cast<uint32_t>(sr->owner_go->layer) & 31u);
                bool found_cam = false;
                for (const auto& ci : active_cams) {
                    if (ci.cam && ci.cam->cam_target_texture) continue;
                    if ((static_cast<uint32_t>(ci.culling_mask) & lb) == 0u) continue;
                    if (!found_cam || ci.depth > mask_cam.depth) {
                        mask_cam = ci;
                        found_cam = true;
                    }
                }
                if (found_cam || active_cams.empty()) {
                    need_sprite_mask = true;
                    break;
                }
            }
        }
        if (need_sprite_mask) {
            struct ActiveSpriteMask {
                const NativeAssetObject* sm = nullptr;
                const NativeAssetObject* sp = nullptr;
                const GpuTextureEntry* te = nullptr;
            };
            std::vector<ActiveSpriteMask> active_sms;
            for (const auto& up : bridge_.objects()) {
                const auto* sm = up.get();
                if (!sm || sm->class_id != 331 || !sm->renderer_enabled || !sm->owner_go ||
                    !is_hierarchy_active(sm->owner_go)) {
                    continue;
                }
                const uint32_t lb = 1u << (static_cast<uint32_t>(sm->owner_go->layer) & 31u);
                if ((static_cast<uint32_t>(mask_cam.culling_mask) & lb) == 0u) continue;
                const auto* sp = (sm->sr_sprite && sm->sr_sprite->class_id == 213)
                                     ? sm->sr_sprite
                                     : nullptr;
                const GpuTextureEntry* te = nullptr;
                if (sp) {
                    te = ensure_gpu_texture_obj(backend, sp->sprite_texture, -1, frame_idx);
                    if (!te) {
                        te = ensure_gpu_texture(backend, sp->sprite_tex_file_key,
                                                sp->sprite_tex_path_id, -1, frame_idx);
                    }
                }
                if (!te && !sm->sr_builtin_white_sprite && sp != nullptr) continue;
                active_sms.push_back(ActiveSpriteMask{sm, sp, te});
            }
            if (!active_sms.empty()) {
                const uint32_t sm_w = std::min(rt_w, config_.max_rt_dim);
                const uint32_t sm_h = std::min(rt_h, config_.max_rt_dim);
                if (sprite_mask_rt_ == kNullTextureHandle || sprite_mask_rt_w_ != sm_w ||
                    sprite_mask_rt_h_ != sm_h) {
                    if (sprite_mask_rt_ != kNullTextureHandle) {
                        backend.destroy_texture(sprite_mask_rt_);
                        sprite_mask_rt_ = kNullTextureHandle;
                    }
                    if (auto rtr = backend.create_render_target(sm_w, sm_h, true); rtr) {
                        sprite_mask_rt_ = rtr.value();
                        sprite_mask_rt_w_ = sm_w;
                        sprite_mask_rt_h_ = sm_h;
                    }
                }
                if (sprite_mask_rt_ != kNullTextureHandle &&
                    backend.begin_render_target(sprite_mask_rt_, true,
                                                Color{0.0f, 0.0f, 0.0f, 0.0f})) {
                    const double mvw = static_cast<double>(sm_w);
                    const double mvh = static_cast<double>(sm_h);
                    const double ppu = mvh / (2.0 * static_cast<double>(mask_cam.ortho_size));
                    static constexpr std::array<uint32_t, 6> kQuadIdx{0u, 1u, 2u, 0u, 2u, 3u};
                    for (const auto& asm_item : active_sms) {
                        const auto* sp = asm_item.sp;
                        const float sp_ppu = (sp && sp->sprite_pixels_to_units > 0.0f)
                                                 ? sp->sprite_pixels_to_units
                                                 : 100.0f;
                        const float uw = (sp && sp->sprite_rect.width > 0.0f)
                                             ? (sp->sprite_rect.width / sp_ppu)
                                             : 1.0f;
                        const float uh = (sp && sp->sprite_rect.height > 0.0f)
                                             ? (sp->sprite_rect.height / sp_ppu)
                                             : 1.0f;
                        const Vec2 piv = sp ? sp->sprite_pivot : Vec2{0.5f, 0.5f};
                        const double lx0 = -static_cast<double>(uw * piv.x);
                        const double lx1 = static_cast<double>(uw * (1.0f - piv.x));
                        const double ly0 = -static_cast<double>(uh * piv.y);
                        const double ly1 = static_cast<double>(uh * (1.0f - piv.y));
                        const Rect uv = (asm_item.te && sp)
                                            ? sprite_rect_to_top_down_uv(sp->sprite_rect,
                                                                         asm_item.te->width,
                                                                         asm_item.te->height)
                                            : Rect{0.0f, 0.0f, 1.0f, 1.0f};
                        const float u0 = uv.x;
                        const float u1 = uv.x + uv.width;
                        const float v0 = uv.y;
                        const float v1 = uv.y + uv.height;
                        const Mat4d mw = compute_world_mat4d(asm_item.sm->owner_go);
                        const double corners[4][2]{
                            {lx0, ly1}, {lx1, ly1}, {lx1, ly0}, {lx0, ly0}};
                        const float uvs[4][2]{{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}};
                        std::array<Vertex2D, 4> qv{};
                        for (size_t ci = 0; ci < 4u; ++ci) {
                            double wx = 0.0, wy = 0.0, wz = 0.0;
                            mw.transform_point(corners[ci][0], corners[ci][1], 0.0, wx, wy, wz);
                            const float sx =
                                static_cast<float>(mvw * 0.5 + (wx - mask_cam.cx) * ppu);
                            const float sy =
                                static_cast<float>(mvh * 0.5 - (wy - mask_cam.cy) * ppu);
                            qv[ci] = Vertex2D{sx, sy, uvs[ci][0], uvs[ci][1],
                                              Color{1.0f, 1.0f, 1.0f, 1.0f}};
                        }
                        Draw2DOptions mopts{};
                        backend.draw_indexed_triangles_ex(
                            asm_item.te ? asm_item.te->handle : kNullTextureHandle, qv, kQuadIdx,
                            mopts);
                    }
                    backend.end_render_target();
                    has_sprite_mask_rt = true;
                    for (auto& wm : world_meshes) {
                        if (wm.mask_rt == kNullTextureHandle &&
                            (wm.stencil_comp == 3 || wm.stencil_comp == 6)) {
                            wm.mask_rt = sprite_mask_rt_;
                            wm.invert_mask = (wm.stencil_comp == 6);
                        }
                    }
                }
            }
        }
    }

    auto ensure_wm_tex = [&](const NativeAssetObject* tex_obj) -> const GpuTextureEntry* {
        return ensure_gpu_texture_obj(backend, tex_obj, -1, frame_idx);
    };
    auto draw_world_mesh_to = [&](const WorldMeshItem& wm, float target_w, float target_h) {
        draw_world_mesh_item(backend, mesh_verts_, stats, ensure_wm_tex, wm, target_w, target_h);
    };
    auto draw_perspective_mesh_list = [&](const std::vector<const WorldMeshItem*>& items,
                                          float target_w, float target_h) {
        draw_perspective_mesh_items(backend, mesh_verts_, stats, ensure_wm_tex, active_lights,
                                    items, target_w, target_h);
    };

    // 3b. Replay dirty immediate-mode GL/Graphics.DrawMeshNow batches into RenderTextures
    // (e.g. Naninovel LayeredActorBehaviour compositing character layers into a RenderTexture).
    {
        std::vector<std::pair<const NativeAssetObject*, bridge_detail::RtDrawNowBatch>> dirty_rts;
        bridge_detail::collect_dirty_rt_draw_batches(&bridge_, dirty_rts);
        for (const auto& [rt, batch] : dirty_rts) {
            if (!rt || rt->class_id != 84 || rt->rt_width <= 0 || rt->rt_height <= 0) continue;
            uint32_t rw = 1u;
            uint32_t rh = 1u;
            compute_capped_temp_rt_size(rt->rt_width, rt->rt_height, rt_w, rt_h,
                                        config_.max_rt_dim, rw, rh);
            auto& slot = cam_rt_gpu_[rt];
            if (slot.handle == kNullTextureHandle || slot.width != rw || slot.height != rh) {
                if (slot.handle != kNullTextureHandle) {
                    backend.destroy_texture(slot.handle);
                    cam_rt_bytes_ = (cam_rt_bytes_ >= slot.gpu_bytes)
                                        ? (cam_rt_bytes_ - slot.gpu_bytes)
                                        : 0u;
                }
                auto rtr = backend.create_render_target(rw, rh, false);
                if (!rtr) {
                    slot = CamRtEntry{};
                    continue;
                }
                const size_t rt_bytes = static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u;
                cam_rt_bytes_ += rt_bytes;
                slot = CamRtEntry{rtr.value(), rw, rh, frame_idx, slot.last_sampled_frame, rt_bytes};
            }
            slot.last_frame = frame_idx;
            {
                std::vector<const NativeAssetObject*> srcs;
                for (const auto& cmd : batch.cmds) {
                    if (cmd.main_tex && cmd.main_tex->class_id == 84) {
                        srcs.push_back(cmd.main_tex);
                    }
                }
                if (!srcs.empty()) {
                    rt_blit_sources_[rt] = std::move(srcs);
                } else {
                    rt_blit_sources_.erase(rt);
                }
            }
            // Pre-ensure textures before beginning the offscreen render pass.
            for (const auto& cmd : batch.cmds) {
                (void)ensure_gpu_texture_obj(backend, cmd.main_tex, -1, frame_idx);
            }
            if (!backend.begin_render_target(slot.handle, batch.clear, batch.clear_color)) {
                continue;
            }
            const float frw = static_cast<float>(rw);
            const float frh = static_cast<float>(rh);
            for (const auto& cmd : batch.cmds) {
                if (cmd.positions.empty() || cmd.indices.size() < 3u) continue;
                const auto* te = ensure_gpu_texture_obj(backend, cmd.main_tex, -1, frame_idx);
                if (!te) continue;
                const size_t vc = cmd.positions.size();
                const bool has_uv = (cmd.uvs.size() >= vc);
                const bool has_col = (cmd.colors.size() >= vc);
                mesh_verts_.resize(vc);
                for (size_t vi = 0; vi < vc; ++vi) {
                    const auto& p = cmd.positions[vi];
                    const float cx = cmd.mvp[0] * p.x + cmd.mvp[4] * p.y + cmd.mvp[8] * p.z +
                                     cmd.mvp[12];
                    const float cy = cmd.mvp[1] * p.x + cmd.mvp[5] * p.y + cmd.mvp[9] * p.z +
                                     cmd.mvp[13];
                    const float cw = cmd.mvp[3] * p.x + cmd.mvp[7] * p.y + cmd.mvp[11] * p.z +
                                     cmd.mvp[15];
                    const float inv_w = (std::fabs(cw) > 1e-6f) ? (1.0f / cw) : 1.0f;
                    const float sx = (cx * inv_w * 0.5f + 0.5f) * frw;
                    const float sy = (0.5f - cy * inv_w * 0.5f) * frh;
                    const float u = has_uv ? cmd.uvs[vi].x : 0.0f;
                    const float v = has_uv ? (1.0f - cmd.uvs[vi].y) : 0.0f;
                    const Color vc_col =
                        has_col ? cmd.colors[vi] : Color{1.0f, 1.0f, 1.0f, 1.0f};
                    mesh_verts_[vi] = Vertex2D{
                        sx, sy, u, v,
                        Color{cmd.tint.r * vc_col.r, cmd.tint.g * vc_col.g,
                              cmd.tint.b * vc_col.b, cmd.tint.a * vc_col.a * cmd.opacity}};
                }
                Draw2DOptions opts{};
                opts.premultiplied_texture = (cmd.main_tex && cmd.main_tex->class_id == 84);
                opts.blur_radius_px = cmd.blur_radius_px;
                opts.blur_axis = cmd.blur_axis;
                const std::string mlow = to_lower_ascii(cmd.mat_name);
                if (mlow.find("additive") != std::string::npos) opts.blend = BlendMode::Additive;
                else if (mlow.find("multiply") != std::string::npos) opts.blend = BlendMode::Multiply;
                else if (mlow.find("screen") != std::string::npos) opts.blend = BlendMode::Screen;
                backend.draw_indexed_triangles_ex(te->handle, mesh_verts_, cmd.indices, opts);
                ++stats.mesh_draws;
            }
            backend.end_render_target();
        }
    }

    // 4. Render active Cameras with assigned RenderTexture (targetTexture).
    std::vector<WorldMeshItem> screen_world_meshes;
    screen_world_meshes.reserve(world_meshes.size());
    {
        std::vector<CamInfo> rt_cams;
        for (const auto& ci : active_cams) {
            if (ci.cam && ci.cam->cam_target_texture &&
                ci.cam->cam_target_texture->class_id == 84 &&
                ci.cam->cam_target_texture->rt_width > 0 &&
                ci.cam->cam_target_texture->rt_height > 0) {
                rt_cams.push_back(ci);
            }
        }
        std::stable_sort(rt_cams.begin(), rt_cams.end(),
                         [](const CamInfo& a, const CamInfo& b) { return a.depth < b.depth; });

        // Determine which offscreen layer RTs (e.g. Naninovel LayeredActorBehaviour targets) are
        // actually referenced by an in-frustum mesh of a visible camera, an active SpriteRenderer,
        // a background material, or an active RawImage. Unreferenced/off-frustum layer RTs skip
        // rendering so their 32-128 MB BC7 atlases are neither uploaded nor kept resident.
        auto is_layer_rt_cam = [](const CamInfo& ci) noexcept {
            return ((static_cast<uint32_t>(ci.culling_mask) & 1u) == 0u) && ci.ortho;
        };
        std::unordered_map<const NativeAssetObject*, std::pair<uint32_t, uint32_t>> rt_dims;
        std::unordered_set<const NativeAssetObject*> layer_rt_targets;
        for (const auto& ci : rt_cams) {
            const auto* rt = ci.cam->cam_target_texture;
            uint32_t rw = 1u, rh = 1u;
            if (is_layer_rt_cam(ci)) {
                compute_capped_temp_rt_size(rt->rt_width, rt->rt_height, rt_w, rt_h,
                                            config_.max_rt_dim, rw, rh);
                layer_rt_targets.insert(rt);
            } else {
                compute_supersampled_rt_size(rt->rt_width, rt->rt_height, rt_w, rt_h,
                                             config_.max_rt_dim, rw, rh);
            }
            rt_dims[rt] = {rw, rh};
        }
        std::unordered_set<const NativeAssetObject*> needed_layer_rts;
        auto mark_needed = [&](const NativeAssetObject* t) {
            if (t && t->class_id == 84) needed_layer_rts.insert(t);
        };
        for (const auto& wm : world_meshes) {
            const auto* wcam = wm.cam.cam;
            const auto* wrt = wcam ? wcam->cam_target_texture : nullptr;
            if (wrt && layer_rt_targets.contains(wrt)) continue;
            float tw = static_cast<float>(rt_w);
            float th = static_cast<float>(rt_h);
            if (wrt) {
                if (auto dit = rt_dims.find(wrt); dit != rt_dims.end()) {
                    tw = static_cast<float>(dit->second.first);
                    th = static_cast<float>(dit->second.second);
                }
            }
            if (!is_world_mesh_in_frustum(wm, tw, th)) continue;
            mark_needed(wm.tex);
        }
        for (const auto* mat : bg_materials_) {
            mark_needed(bridge_.get_material_texture(mat, "_MainTex"));
            mark_needed(bridge_.get_material_texture(mat, "_TransitionTex"));
        }
        for (const auto& up : bridge_.objects()) {
            const auto* obj = up.get();
            if (!obj || !obj->owner_go || !is_hierarchy_active(obj->owner_go)) continue;
            if (obj->class_id == 212 && obj->renderer_enabled && obj->sr_color.a > 0.01f &&
                obj->sr_sprite && obj->sr_sprite->class_id == 213) {
                mark_needed(obj->sr_sprite->sprite_texture);
            } else if (obj->ui_has_graphic && obj->ui_is_raw_image) {
                mark_needed(obj->ui_texture);
                if (host) mark_needed(bridge_.read_live_ui_texture(host, *obj));
            }
        }
        // Propagate transitively if an already-needed layer RT samples another layer RT.
        bool added_transitive = true;
        while (added_transitive) {
            added_transitive = false;
            for (const auto& wm : world_meshes) {
                const auto* wrt = wm.cam.cam ? wm.cam.cam->cam_target_texture : nullptr;
                if (!wrt || !needed_layer_rts.contains(wrt) || !layer_rt_targets.contains(wrt)) {
                    continue;
                }
                if (wm.tex && wm.tex->class_id == 84 &&
                    needed_layer_rts.insert(wm.tex).second) {
                    added_transitive = true;
                }
            }
        }

        std::unordered_set<const NativeAssetObject*> cleared_rts;
        for (const auto& ci : rt_cams) {
            const auto* rt = ci.cam->cam_target_texture;
            const bool is_layer_rt = is_layer_rt_cam(ci);
            if (is_layer_rt && !needed_layer_rts.contains(rt)) {
                continue;
            }
            const auto [rw, rh] = rt_dims[rt];
            struct RtCamSprite {
                const NativeAssetObject* sr = nullptr;
                const GpuTextureEntry* te = nullptr;
                float wx = 0.0f, wy = 0.0f, wz = 0.0f;
                float sx = 1.0f, sy = 1.0f, rot = 0.0f;
            };
            std::vector<RtCamSprite> rt_sprites;
            for (const auto& up : bridge_.objects()) {
                const auto* sr = up.get();
                if (!sr || sr->class_id != 212 || !sr->renderer_enabled || !sr->owner_go ||
                    !is_hierarchy_active(sr->owner_go) || sr->sr_color.a <= 0.01f) {
                    continue;
                }
                const bool has_valid_sprite = (sr->sr_sprite && sr->sr_sprite->class_id == 213);
                const bool allow_solid =
                    sr->sr_builtin_white_sprite ||
                    (sr->sr_has_size && sr->sr_size.x > 0.0f && sr->sr_size.y > 0.0f);
                if (!has_valid_sprite && !allow_solid) continue;
                const uint32_t lb = 1u << (static_cast<uint32_t>(sr->owner_go->layer) & 31u);
                if ((static_cast<uint32_t>(ci.culling_mask) & lb) == 0u) continue;
                const GpuTextureEntry* te = nullptr;
                if (has_valid_sprite) {
                    const auto* sp = sr->sr_sprite;
                    te = ensure_gpu_texture_obj(backend, sp->sprite_texture, -1, frame_idx);
                    if (!te) {
                        te = ensure_gpu_texture(backend, sp->sprite_tex_file_key,
                                                sp->sprite_tex_path_id, -1, frame_idx);
                    }
                }
                if (!te && !allow_solid) continue;
                RtCamSprite item{};
                item.sr = sr;
                item.te = te;
                compute_world_trs_2d(sr->owner_go, item.wx, item.wy, item.wz, item.sx, item.sy,
                                     item.rot);
                rt_sprites.push_back(item);
            }
            bool has_rt_mesh = false;
            const float rtfw = static_cast<float>(rw);
            const float rtfh = static_cast<float>(rh);
            for (const auto& wm : world_meshes) {
                if (wm.cam.cam == ci.cam) {
                    if (!is_world_mesh_in_frustum(wm, rtfw, rtfh)) continue;
                    has_rt_mesh = true;
                    (void)ensure_gpu_texture_obj(backend, wm.tex, -1, frame_idx);
                }
            }
            if (!has_rt_mesh && rt_sprites.empty() && !rt->runtime_rgba.empty()) {
                continue;
            }
            std::stable_sort(rt_sprites.begin(), rt_sprites.end(),
                             [](const RtCamSprite& a, const RtCamSprite& b) {
                                 if (a.sr->sorting_layer_id != b.sr->sorting_layer_id) {
                                     return a.sr->sorting_layer_id < b.sr->sorting_layer_id;
                                 }
                                 if (a.sr->sorting_order != b.sr->sorting_order) {
                                     return a.sr->sorting_order < b.sr->sorting_order;
                                 }
                                 return a.wz > b.wz;
                             });
            auto& slot = cam_rt_gpu_[rt];
            if (slot.handle == kNullTextureHandle || slot.width != rw || slot.height != rh) {
                if (slot.handle != kNullTextureHandle) {
                    backend.destroy_texture(slot.handle);
                    cam_rt_bytes_ = (cam_rt_bytes_ >= slot.gpu_bytes)
                                        ? (cam_rt_bytes_ - slot.gpu_bytes)
                                        : 0u;
                }
                auto rtr = backend.create_render_target(rw, rh, false);
                if (!rtr) {
                    slot = CamRtEntry{};
                    continue;
                }
                const size_t rt_bytes = static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u;
                cam_rt_bytes_ += rt_bytes;
                slot = CamRtEntry{rtr.value(), rw, rh, frame_idx, slot.last_sampled_frame, rt_bytes};
            }
            slot.last_frame = frame_idx;
            const bool first_pass = cleared_rts.insert(rt).second;
            const bool do_clear =
                first_pass && (ci.cam->cam_clear_flags == 1 || ci.cam->cam_clear_flags == 2);
            if (!backend.begin_render_target(slot.handle, do_clear, ci.cam->cam_bg_color)) {
                continue;
            }
            if (!ci.ortho) {
                std::vector<const WorldMeshItem*> rt_persp;
                for (const auto& wm : world_meshes) {
                    if (wm.cam.cam != ci.cam) continue;
                    if (wm.mask_rt == kNullTextureHandle) {
                        rt_persp.push_back(&wm);
                    } else {
                        if (!rt_persp.empty()) {
                            draw_perspective_mesh_list(rt_persp, static_cast<float>(rw),
                                                       static_cast<float>(rh));
                            rt_persp.clear();
                        }
                        draw_world_mesh_to(wm, static_cast<float>(rw), static_cast<float>(rh));
                    }
                }
                if (!rt_persp.empty()) {
                    draw_perspective_mesh_list(rt_persp, static_cast<float>(rw),
                                               static_cast<float>(rh));
                }
            } else {
                for (const auto& wm : world_meshes) {
                    if (wm.cam.cam == ci.cam) {
                        draw_world_mesh_to(wm, static_cast<float>(rw), static_cast<float>(rh));
                    }
                }
            }
            if (!rt_sprites.empty()) {
                const float rvw = static_cast<float>(rw);
                const float rvh = static_cast<float>(rh);
                const float rppu = rvh / (2.0f * ci.ortho_size);
                for (const auto& ws : rt_sprites) {
                    const auto* sp = (ws.sr->sr_sprite && ws.sr->sr_sprite->class_id == 213)
                                         ? ws.sr->sr_sprite
                                         : nullptr;
                    const float ppu = (sp && sp->sprite_pixels_to_units > 0.0f)
                                          ? sp->sprite_pixels_to_units
                                          : 100.0f;
                    const float unit_w =
                        (ws.sr->sr_has_size && ws.sr->sr_size.x > 0.0f)
                            ? ws.sr->sr_size.x
                            : (sp && sp->sprite_rect.width > 0.0f ? sp->sprite_rect.width / ppu
                                                                  : 1.0f);
                    const float unit_h =
                        (ws.sr->sr_has_size && ws.sr->sr_size.y > 0.0f)
                            ? ws.sr->sr_size.y
                            : (sp && sp->sprite_rect.height > 0.0f ? sp->sprite_rect.height / ppu
                                                                   : 1.0f);
                    const Vec2 pivot = sp ? sp->sprite_pivot : Vec2{0.5f, 0.5f};
                    Draw2DOptions sopts{};
                    Color sr_tint = ws.sr->sr_color;
                    resolve_sprite_renderer_draw_options(
                        bridge_, ws.sr, sp, ws.te, kNullTextureHandle,
                        /*allow_sprite_mask=*/false, sopts, sr_tint);
                    if (!ci.ortho) {
                        const double lx0 = -static_cast<double>(unit_w * pivot.x);
                        const double lx1 = static_cast<double>(unit_w * (1.0f - pivot.x));
                        const double ly0 = -static_cast<double>(unit_h * pivot.y);
                        const double ly1 = static_cast<double>(unit_h * (1.0f - pivot.y));
                        Rect uv = (ws.te && sp)
                                      ? sprite_rect_to_top_down_uv(sp->sprite_rect, ws.te->width,
                                                                   ws.te->height)
                                      : Rect{0.0f, 0.0f, 1.0f, 1.0f};
                        apply_sprite_material_tex_st(bridge_, ws.sr, uv);
                        if (ws.sr->sr_flip_x) { uv.x += uv.width; uv.width = -uv.width; }
                        if (ws.sr->sr_flip_y) { uv.y += uv.height; uv.height = -uv.height; }
                        const float u0 = uv.x, u1 = uv.x + uv.width;
                        const float v0 = uv.y, v1 = uv.y + uv.height;
                        const double corners[4][2]{{lx0, ly1}, {lx1, ly1}, {lx1, ly0}, {lx0, ly0}};
                        const float uvs[4][2]{{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}};
                        const Mat4d sworld = compute_world_mat4d(ws.sr->owner_go);
                        const double near_z = static_cast<double>(ci.near_clip);
                        const double fov_rad =
                            static_cast<double>(ci.fov_deg) * (3.14159265358979323846 / 180.0);
                        const double fy = 1.0 / std::tan(fov_rad * 0.5);
                        const double fx =
                            fy / (static_cast<double>(rvw) / std::max(1.0, static_cast<double>(rvh)));
                        std::array<Vertex2D, 4> qv{};
                        bool visible = true;
                        for (size_t k = 0; k < 4u; ++k) {
                            double wx = 0.0, wy = 0.0, wz = 0.0;
                            sworld.transform_point(corners[k][0], corners[k][1], 0.0, wx, wy, wz);
                            double vx = 0.0, vy = 0.0, vz = 0.0;
                            ci.world_to_view(wx, wy, wz, vx, vy, vz);
                            if (vz < near_z) {
                                visible = false;
                                break;
                            }
                            const float sx = static_cast<float>(rvw * 0.5 * (1.0 + (vx * fx) / vz));
                            const float sy = static_cast<float>(rvh * 0.5 * (1.0 - (vy * fy) / vz));
                            qv[k] = Vertex2D{sx, sy, uvs[k][0], uvs[k][1], sr_tint};
                        }
                        if (visible) {
                            static constexpr std::array<uint32_t, 6> kQuadIdx{0u, 1u, 2u,
                                                                              0u, 2u, 3u};
                            backend.draw_indexed_triangles_ex(
                                ws.te ? ws.te->handle : kNullTextureHandle, qv, kQuadIdx, sopts);
                            ++stats.sprite_draws;
                        }
                        continue;
                    }
                    const float sw_px = unit_w * std::fabs(ws.sx) * rppu;
                    const float sh_px = unit_h * std::fabs(ws.sy) * rppu;
                    const float cx = rvw * 0.5f + (ws.wx - ci.cx) * rppu;
                    const float cy = rvh * 0.5f - (ws.wy - ci.cy) * rppu;
                    const float qx = cx - sw_px * pivot.x;
                    const float qy = cy - sh_px * (1.0f - pivot.y);
                    Rect uv = (ws.te && sp)
                                  ? sprite_rect_to_top_down_uv(sp->sprite_rect, ws.te->width,
                                                               ws.te->height)
                                  : Rect{0.0f, 0.0f, 1.0f, 1.0f};
                    apply_sprite_material_tex_st(bridge_, ws.sr, uv);
                    if (ws.sr->sr_flip_x || ws.sx < 0.0f) {
                        uv.x += uv.width;
                        uv.width = -uv.width;
                    }
                    if (ws.sr->sr_flip_y || ws.sy < 0.0f) {
                        uv.y += uv.height;
                        uv.height = -uv.height;
                    }
                    submit_ortho_sprite_quad(backend, ws.te ? ws.te->handle : kNullTextureHandle,
                                             Rect{qx, qy, sw_px, sh_px}, uv, sr_tint, ws.rot,
                                             sopts);
                    ++stats.sprite_draws;
                }
            }
            backend.end_render_target();
        }
        for (auto& wm : world_meshes) {
            if (!wm.cam.cam || !wm.cam.cam->cam_target_texture) {
                screen_world_meshes.push_back(std::move(wm));
            }
        }
        world_meshes = std::move(screen_world_meshes);
    }

    if (on_begin_scene_pass) {
        on_begin_scene_pass();
    }

    auto draw_camera_plane_videos = [&](int32_t target_render_mode) {
        for (const auto& up : bridge_.objects()) {
            const auto* vp = up.get();
            if (!vp || vp->class_id != 328 || vp->destroyed || !vp->enabled ||
                vp->vp_render_mode != target_render_mode || vp->vp_target_camera_alpha <= 0.002f) {
                continue;
            }
            if (!vp->vp_playing && !vp->vp_paused && !vp->vp_prepared) continue;
            if (vp->owner_go && !is_hierarchy_active(vp->owner_go)) continue;
            const auto* vtex = bridge_.get_video_player_output_texture(vp);
            if (!vtex || vtex->rt_width <= 0 || vtex->rt_height <= 0) continue;
            const auto* te = ensure_gpu_texture_obj(backend, vtex, -1, frame_idx);
            if (!te || te->width == 0u || te->height == 0u) continue;
            const float sw = static_cast<float>(te->width);
            const float sh = static_cast<float>(te->height);
            float qw = vw, qh = vh, qx = 0.0f, qy = 0.0f;
            switch (vp->vp_aspect_ratio) {
                case 0: // NoScaling
                    qw = sw;
                    qh = sh;
                    qx = (vw - qw) * 0.5f;
                    qy = (vh - qh) * 0.5f;
                    break;
                case 1: // FitVertically
                    qh = vh;
                    qw = vh * (sw / sh);
                    qx = (vw - qw) * 0.5f;
                    break;
                case 2: // FitHorizontally
                    qw = vw;
                    qh = vw * (sh / sw);
                    qy = (vh - qh) * 0.5f;
                    break;
                case 3: // FitInside
                    if (sw / sh > vw / vh) {
                        qw = vw;
                        qh = vw * (sh / sw);
                        qy = (vh - qh) * 0.5f;
                    } else {
                        qh = vh;
                        qw = vh * (sw / sh);
                        qx = (vw - qw) * 0.5f;
                    }
                    break;
                case 4: // FitOutside
                    if (sw / sh < vw / vh) {
                        qw = vw;
                        qh = vw * (sh / sw);
                        qy = (vh - qh) * 0.5f;
                    } else {
                        qh = vh;
                        qw = vh * (sw / sh);
                        qx = (vw - qw) * 0.5f;
                    }
                    break;
                case 5: // Stretch
                default:
                    break;
            }
            backend.draw_quad(QuadDrawCmd{te->handle, Rect{qx, qy, qw, qh},
                                          Rect{0.0f, 0.0f, 1.0f, 1.0f},
                                          Color{1.0f, 1.0f, 1.0f, vp->vp_target_camera_alpha}});
        }
    };
    draw_camera_plane_videos(0); // VideoRenderMode.CameraFarPlane

    // 5. Background material / transition cross-fade.
    auto draw_bg_tex = [&](const GpuTextureEntry& tex, const Color& col) {
        if (col.a <= 0.002f || tex.width == 0u || tex.height == 0u) return;
        const float src_aspect = static_cast<float>(tex.width) / static_cast<float>(tex.height);
        const float dst_aspect = vw / vh;
        float qw = vw, qh = vh, qx = 0.0f, qy = 0.0f;
        const float ratio =
            std::max(src_aspect, dst_aspect) / std::max(0.01f, std::min(src_aspect, dst_aspect));
        // Unity 2:1 power-of-two backgrounds (e.g. 4096x2048 / 2048x1024 CGs) preserve their true
        // 2:1 aspect ratio and height-fit ("Cover") across 16:9 viewports (8/9 horizontal crop),
        // matching Unity ortho-camera height-fit without 80px letterbox bars or vertical stretch.
        const bool is_pot_2x1 = (tex.width & (tex.width - 1u)) == 0u &&
                                (tex.height & (tex.height - 1u)) == 0u &&
                                tex.width == tex.height * 2u && tex.width >= 1024u;
        const bool use_cover =
            (config_.bg_cover_close_aspect && ratio <= 1.6f) || (is_pot_2x1 && ratio <= 1.25f);
        if (use_cover ? (src_aspect < dst_aspect) : (src_aspect > dst_aspect)) {
            qh = vw / src_aspect;
            qy = (vh - qh) * 0.5f;
        } else {
            qw = vh * src_aspect;
            qx = (vw - qw) * 0.5f;
        }
        backend.draw_quad(QuadDrawCmd{tex.handle, Rect{qx, qy, qw, qh},
                                      Rect{0.0f, 0.0f, 1.0f, 1.0f}, col});
    };
    if (!bg_materials_.empty()) {
        // Track materials owned by MeshRenderers so SpriteDicing/character atlases (custom
        // diced meshes with >4 vertices, or inactive/disabled MeshRenderers, or meshes already
        // rendered in the world_meshes pass) are never mistakenly drawn as flat fullscreen quads.
        std::unordered_set<const NativeAssetObject*> skip_bg_mats;
        for (const auto& wm : world_meshes) {
            if (wm.mat) skip_bg_mats.insert(wm.mat);
        }
        for (const auto& up : bridge_.objects()) {
            const auto* mr = up.get();
            if (!mr || mr->class_id != 23) continue;
            const auto* m = bridge_.get_renderer_material(mr);
            if (!m) continue;
            const auto* mesh_nat = bridge_.find_mesh_filter_mesh(mr->owner_go);
            const auto* md = mesh_nat ? bridge_.get_mesh_data(mesh_nat) : nullptr;
            const bool is_custom_diced_mesh = (md && md->positions.size() > 4u);
            const bool is_hidden =
                (!mr->renderer_enabled || !mr->owner_go || !is_hierarchy_active(mr->owner_go));
            if (is_custom_diced_mesh || is_hidden) {
                skip_bg_mats.insert(m);
            }
        }
        for (const auto* mat : bg_materials_) {
            if (skip_bg_mats.contains(mat)) continue;
            const auto* main_nat = bridge_.get_material_texture(mat, "_MainTex");
            // Skip SpriteDicing atlases whose textures belong to a DicedSpriteRenderer rather than
            // a fullscreen background quad (e.g. character atlases preloaded before mesh upload).
            if (main_nat && main_nat->name_utf8.find(" 00") != std::string::npos &&
                main_nat->rt_height > main_nat->rt_width) {
                continue;
            }
            const auto* trans_nat = bridge_.get_material_texture(mat, "_TransitionTex");
            const float progress = std::clamp(
                bridge_.get_material_float(mat, "_TransitionProgress").value_or(0.0f), 0.0f, 1.0f);
            auto tint_opt = bridge_.get_material_color(mat, "_TintColor");
            if (!tint_opt) tint_opt = bridge_.get_material_color(mat, "_Color");
            Color tint = tint_opt.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
            if (!tint_opt) {
                if (auto op = bridge_.get_material_float(mat, "_Opacity")) {
                    tint.a = std::clamp(op.value(), 0.0f, 1.0f);
                }
            }
            tint.a = std::clamp(tint.a, 0.0f, 1.0f);
            if (tint.a <= 0.002f) continue;
            auto lookup_tex = [&](const NativeAssetObject* tn) -> const GpuTextureEntry* {
                if (!tn || tn->file_key.empty() || tn->path_id == 0) return nullptr;
                const auto* e = ensure_gpu_texture(backend, tn->file_key, tn->path_id, -1,
                                                   frame_idx);
                return (e && e->width >= 256u && e->height >= 256u) ? e : nullptr;
            };
            const auto* main_e = lookup_tex(main_nat);
            const auto* trans_e = lookup_tex(trans_nat);
            if (trans_e && progress >= 0.999f) {
                draw_bg_tex(*trans_e, tint);
            } else if (trans_e && progress > 0.001f) {
                if (main_e) {
                    draw_bg_tex(*main_e, Color{tint.r, tint.g, tint.b, tint.a * (1.0f - progress)});
                }
                draw_bg_tex(*trans_e, Color{tint.r, tint.g, tint.b, tint.a * progress});
            } else if (main_e) {
                draw_bg_tex(*main_e, tint);
            }
        }
    } else if (!active_bg_key_.empty()) {
        const GpuTextureEntry* bg_e = nullptr;
        if (auto it = gpu_textures_.find(active_bg_key_); it != gpu_textures_.end()) {
            it->second.last_frame = frame_idx;
            bg_e = &it->second;
        } else if (active_bg_tex_ptr_) {
            bg_e = ensure_gpu_texture_obj(backend, active_bg_tex_ptr_, -1, frame_idx);
        } else if (!active_bg_file_key_.empty() && active_bg_path_id_ != 0) {
            bg_e = ensure_gpu_texture(backend, active_bg_file_key_, active_bg_path_id_, -1,
                                      frame_idx);
        }
        if (bg_e) {
            draw_bg_tex(*bg_e, Color{1.0f, 1.0f, 1.0f, 1.0f});
        }
    }

    // 6. Collect & sort world-space 2D SpriteRenderers (class_id == 212) to interleave in true
    // depth order with world_meshes and root Canvases (Pass 7) and support SpriteDrawMode.Sliced.
    struct WorldSpriteItem {
        const NativeAssetObject* sr = nullptr;
        CamInfo cam{};
        Mat4d world{};
        float cam_depth = 0.0f;
        float cam_x = 0.0f;
        float cam_y = 0.0f;
        float ortho_size = 5.0f;
        float wx = 0.0f, wy = 0.0f, wz = 0.0f;
        double view_z = 0.0;
        float sx = 1.0f, sy = 1.0f, rot = 0.0f;
    };
    std::vector<WorldSpriteItem> world_sprites;
    {
        for (const auto& up : bridge_.objects()) {
            const auto* sr = up.get();
            if (!sr || sr->class_id != 212 || !sr->renderer_enabled || !sr->owner_go ||
                !is_hierarchy_active(sr->owner_go) || sr->sr_color.a <= 0.01f) {
                continue;
            }
            const bool has_valid_sprite = (sr->sr_sprite && sr->sr_sprite->class_id == 213);
            const bool allow_solid =
                sr->sr_builtin_white_sprite ||
                (sr->sr_has_size && sr->sr_size.x > 0.0f && sr->sr_size.y > 0.0f);
            if (!has_valid_sprite && !allow_solid) continue;
            const uint32_t lb = 1u << (static_cast<uint32_t>(sr->owner_go->layer) & 31u);
            CamInfo chosen{};
            bool found_cam = false;
            for (const auto& ci : active_cams) {
                if (ci.cam && ci.cam->cam_target_texture) continue;
                if ((static_cast<uint32_t>(ci.culling_mask) & lb) == 0u) continue;
                if (!found_cam || ci.depth > chosen.depth) {
                    chosen = ci;
                    found_cam = true;
                }
            }
            if (!found_cam && !active_cams.empty()) continue;
            WorldSpriteItem item{};
            item.sr = sr;
            item.cam = chosen;
            item.world = compute_world_mat4d(sr->owner_go);
            item.cam_depth = chosen.depth;
            item.cam_x = chosen.cx;
            item.cam_y = chosen.cy;
            item.ortho_size = chosen.ortho_size;
            compute_world_trs_2d(sr->owner_go, item.wx, item.wy, item.wz, item.sx, item.sy,
                                 item.rot);
            double vx = 0.0, vy = 0.0, vz = item.wz;
            if (found_cam) {
                chosen.world_to_view(item.world.m[12], item.world.m[13], item.world.m[14], vx, vy,
                                     vz);
            }
            item.view_z = vz;
            world_sprites.push_back(item);
        }
        if (!world_sprites.empty()) {
            std::stable_sort(world_sprites.begin(), world_sprites.end(),
                             [](const WorldSpriteItem& a, const WorldSpriteItem& b) {
                                 if (std::fabs(a.cam_depth - b.cam_depth) > 1e-4f) {
                                     return a.cam_depth < b.cam_depth;
                                 }
                                 if (a.sr->sorting_layer_id != b.sr->sorting_layer_id) {
                                     return a.sr->sorting_layer_id < b.sr->sorting_layer_id;
                                 }
                                 if (a.sr->sorting_order != b.sr->sorting_order) {
                                     return a.sr->sorting_order < b.sr->sorting_order;
                                 }
                                 return (!a.cam.ortho && !b.cam.ortho) ? (a.view_z > b.view_z)
                                                                       : (a.wz > b.wz);
                             });
        }
    }
    auto draw_world_sprite = [&](const WorldSpriteItem& ws) {
        const auto* sp =
            (ws.sr->sr_sprite && ws.sr->sr_sprite->class_id == 213) ? ws.sr->sr_sprite : nullptr;
        const GpuTextureEntry* te = nullptr;
        if (sp) {
            te = ensure_gpu_texture_obj(backend, sp->sprite_texture, -1, frame_idx);
            if (!te) {
                te = ensure_gpu_texture(backend, sp->sprite_tex_file_key, sp->sprite_tex_path_id,
                                        -1, frame_idx);
            }
        }
        const bool allow_solid =
            ws.sr->sr_builtin_white_sprite ||
            (ws.sr->sr_has_size && ws.sr->sr_size.x > 0.0f && ws.sr->sr_size.y > 0.0f);
        if (!te && !allow_solid) return;
        const float ppu = (sp && sp->sprite_pixels_to_units > 0.0f) ? sp->sprite_pixels_to_units
                                                                    : 100.0f;
        const float unit_w =
            (ws.sr->sr_has_size && ws.sr->sr_size.x > 0.0f)
                ? ws.sr->sr_size.x
                : (sp && sp->sprite_rect.width > 0.0f ? sp->sprite_rect.width / ppu : 1.0f);
        const float unit_h =
            (ws.sr->sr_has_size && ws.sr->sr_size.y > 0.0f)
                ? ws.sr->sr_size.y
                : (sp && sp->sprite_rect.height > 0.0f ? sp->sprite_rect.height / ppu : 1.0f);
        const Vec2 pivot = sp ? sp->sprite_pivot : Vec2{0.5f, 0.5f};
        Draw2DOptions sopts{};
        Color sr_tint = ws.sr->sr_color;
        resolve_sprite_renderer_draw_options(
            bridge_, ws.sr, sp, te, has_sprite_mask_rt ? sprite_mask_rt_ : kNullTextureHandle,
            /*allow_sprite_mask=*/true, sopts, sr_tint);

        if (!ws.cam.ortho) {
            const double lx0 = -static_cast<double>(unit_w * pivot.x);
            const double lx1 = static_cast<double>(unit_w * (1.0f - pivot.x));
            const double ly0 = -static_cast<double>(unit_h * pivot.y);
            const double ly1 = static_cast<double>(unit_h * (1.0f - pivot.y));
            Rect uv = (te && sp)
                          ? sprite_rect_to_top_down_uv(sp->sprite_rect, te->width, te->height)
                          : Rect{0.0f, 0.0f, 1.0f, 1.0f};
            apply_sprite_material_tex_st(bridge_, ws.sr, uv);
            if (ws.sr->sr_flip_x) { uv.x += uv.width; uv.width = -uv.width; }
            if (ws.sr->sr_flip_y) { uv.y += uv.height; uv.height = -uv.height; }
            const float u0 = uv.x, u1 = uv.x + uv.width;
            const float v0 = uv.y, v1 = uv.y + uv.height;
            const double corners[4][2]{{lx0, ly1}, {lx1, ly1}, {lx1, ly0}, {lx0, ly0}};
            const float uvs[4][2]{{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}};
            const double near_z = static_cast<double>(ws.cam.near_clip);
            const double fov_rad =
                static_cast<double>(ws.cam.fov_deg) * (3.14159265358979323846 / 180.0);
            const double fy = 1.0 / std::tan(fov_rad * 0.5);
            const double fx = fy / (static_cast<double>(vw) / std::max(1.0, static_cast<double>(vh)));
            std::array<Vertex2D, 4> qv{};
            for (size_t ci = 0; ci < 4u; ++ci) {
                double wx = 0.0, wy = 0.0, wz = 0.0;
                ws.world.transform_point(corners[ci][0], corners[ci][1], 0.0, wx, wy, wz);
                double vx = 0.0, vy = 0.0, vz = 0.0;
                ws.cam.world_to_view(wx, wy, wz, vx, vy, vz);
                if (vz < near_z) return;
                const float sx = static_cast<float>(vw * 0.5 * (1.0 + (vx * fx) / vz));
                const float sy = static_cast<float>(vh * 0.5 * (1.0 - (vy * fy) / vz));
                qv[ci] = Vertex2D{sx, sy, uvs[ci][0], uvs[ci][1], sr_tint};
            }
            static constexpr std::array<uint32_t, 6> kQuadIdx{0u, 1u, 2u, 0u, 2u, 3u};
            backend.draw_indexed_triangles_ex(te ? te->handle : kNullTextureHandle, qv, kQuadIdx,
                                              sopts);
            ++stats.sprite_draws;
            return;
        }

        const float px_per_unit = vh / (2.0f * ws.ortho_size);
        const float sw_px = unit_w * std::fabs(ws.sx) * px_per_unit;
        const float sh_px = unit_h * std::fabs(ws.sy) * px_per_unit;
        const float cx = vw * 0.5f + (ws.wx - ws.cam_x) * px_per_unit;
        const float cy = vh * 0.5f - (ws.wy - ws.cam_y) * px_per_unit;
        const float qx = cx - sw_px * pivot.x;
        const float qy = cy - sh_px * (1.0f - pivot.y);
        const bool has_border =
            sp && (sp->sprite_border.x > 0.0f || sp->sprite_border.y > 0.0f ||
                   sp->sprite_border.z > 0.0f || sp->sprite_border.w > 0.0f);
        if (te && sp && ws.sr->sr_draw_mode == 1 && has_border) {
            std::vector<UiQuadItem> sliced_quads;
            sliced_quads.reserve(9u);
            const float slice_scale = (ppu > 1e-3f) ? (px_per_unit / ppu) : 1.0f;
            append_nine_slice_quads(sliced_quads, te->handle, Rect{qx, qy, sw_px, sh_px},
                                    sp->sprite_rect, sp->sprite_border, te->width, te->height,
                                    slice_scale, sr_tint, 1.0f, ws.rot);
            if (sopts.blend == BlendMode::Alpha && sopts.mask_texture == kNullTextureHandle) {
                submit_ui_quads(backend, sliced_quads);
            } else {
                for (const auto& sq : sliced_quads) {
                    submit_ortho_sprite_quad(backend, sq.texture, sq.screen_rect, sq.uv, sq.tint,
                                             sq.rotation_rad, sopts);
                }
            }
            ++stats.sprite_draws;
            return;
        }
        Rect uv = (te && sp)
                      ? sprite_rect_to_top_down_uv(sp->sprite_rect, te->width, te->height)
                      : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        apply_sprite_material_tex_st(bridge_, ws.sr, uv);
        if (ws.sr->sr_flip_x || ws.sx < 0.0f) {
            uv.x += uv.width;
            uv.width = -uv.width;
        }
        if (ws.sr->sr_flip_y || ws.sy < 0.0f) {
            uv.y += uv.height;
            uv.height = -uv.height;
        }
        submit_ortho_sprite_quad(backend, te ? te->handle : kNullTextureHandle,
                                 Rect{qx, qy, sw_px, sh_px}, uv, sr_tint, ws.rot, sopts);
        ++stats.sprite_draws;
    };

    // 7. Collect & sort active root Canvases and interleave with screen world meshes.
    std::vector<RootCanvasItem> root_canvases = collect_sorted_root_canvases(bridge_.objects());
    stats.canvases = root_canvases.size();
    if (config_.min_loading_ms > 0) {
        for (auto& rc : root_canvases) {
            if (to_lower_ascii(rc.go->name_utf8).find("loading") != std::string::npos) {
                if (loading_hold_until_ms_ == 0) {
                    loading_hold_until_ms_ = total_ms + config_.min_loading_ms;
                }
                if (total_ms < loading_hold_until_ms_) {
                    rc.anc_alpha = 1.0f;
                }
            }
        }
    }

    size_t next_world_mesh = 0;
    size_t next_world_sprite = 0;
    auto sprite_before_mesh = [](const WorldSpriteItem& ws, const WorldMeshItem& wm) -> bool {
        if (std::fabs(ws.cam_depth - wm.cam.depth) > 1e-4f) {
            return ws.cam_depth < wm.cam.depth;
        }
        if (ws.sr->sorting_layer_id != wm.sorting_layer_id) {
            return ws.sr->sorting_layer_id < wm.sorting_layer_id;
        }
        if (ws.sr->sorting_order != wm.sort_order) {
            return ws.sr->sorting_order < wm.sort_order;
        }
        return static_cast<double>(ws.wz) > wm.world.wz();
    };
    auto draw_world_items_before_canvas = [&](const RootCanvasItem* rc) {
        auto mesh_before = [&](const WorldMeshItem& wm) -> bool {
            if (!rc) return true;
            if (std::fabs(wm.cam.depth - rc->cam_depth) > 1e-4f) {
                return wm.cam.depth < rc->cam_depth;
            }
            if (wm.sorting_layer_id != rc->sorting_layer_id) {
                return wm.sorting_layer_id < rc->sorting_layer_id;
            }
            return wm.sort_order < rc->sorting_order;
        };
        auto sprite_before = [&](const WorldSpriteItem& ws) -> bool {
            if (!rc) return true;
            if (std::fabs(ws.cam_depth - rc->cam_depth) > 1e-4f) {
                return ws.cam_depth < rc->cam_depth;
            }
            if (ws.sr->sorting_layer_id != rc->sorting_layer_id) {
                return ws.sr->sorting_layer_id < rc->sorting_layer_id;
            }
            return ws.sr->sorting_order < rc->sorting_order;
        };
        while (true) {
            const bool have_m =
                next_world_mesh < world_meshes.size() && mesh_before(world_meshes[next_world_mesh]);
            const bool have_s = next_world_sprite < world_sprites.size() &&
                                sprite_before(world_sprites[next_world_sprite]);
            if (!have_m && !have_s) break;
            if (have_s &&
                (!have_m ||
                 sprite_before_mesh(world_sprites[next_world_sprite],
                                    world_meshes[next_world_mesh]))) {
                draw_world_sprite(world_sprites[next_world_sprite++]);
            } else {
                const auto& first_wm = world_meshes[next_world_mesh];
                if (!first_wm.cam.ortho && first_wm.mask_rt == kNullTextureHandle) {
                    const NativeAssetObject* batch_cam = first_wm.cam.cam;
                    const int32_t batch_layer = first_wm.sorting_layer_id;
                    std::vector<const WorldMeshItem*> batch_items;
                    while (next_world_mesh < world_meshes.size() &&
                           mesh_before(world_meshes[next_world_mesh]) &&
                           !world_meshes[next_world_mesh].cam.ortho &&
                           world_meshes[next_world_mesh].cam.cam == batch_cam &&
                           world_meshes[next_world_mesh].sorting_layer_id == batch_layer &&
                           world_meshes[next_world_mesh].mask_rt == kNullTextureHandle) {
                        batch_items.push_back(&world_meshes[next_world_mesh++]);
                    }
                    draw_perspective_mesh_list(batch_items, vw, vh);
                } else {
                    draw_world_mesh_to(world_meshes[next_world_mesh++], vw, vh);
                }
            }
        }
    };
    render_ui_canvases(backend, host, vw, vh, rt_w, rt_h, frame_idx, root_canvases,
                       draw_world_items_before_canvas, &out_ui_hits, stats, diag);
    draw_camera_plane_videos(1); // VideoRenderMode.CameraNearPlane

    // Byte-budgeted LRU eviction for file-backed GPU textures and idle RenderTextures.
    evict_cam_rts_if_needed(backend, frame_idx);
    evict_gpu_textures_if_needed(backend, frame_idx);

    if (diag.dump_diag_go && !diag.diag_go_name.empty()) {
        std::printf("[SCENE-DUMP] frame=%d cams=%zu lights=%zu world_meshes=%zu bg_mats=%zu canvases=%zu\n",
                    frame_idx, active_cams.size(), active_lights.size(), world_meshes.size(),
                    bg_materials_.size(), root_canvases.size());
        for (const auto& li : active_lights) {
            std::printf("  [LIGHT] type=%d pos=(%.2f,%.2f,%.2f) dir=(%.2f,%.2f,%.2f) "
                        "col=(%.2f,%.2f,%.2f) int=%.2f range=%.2f spot=%.1f/%.1f mask=0x%x\n",
                        li.type, li.position.x, li.position.y, li.position.z, li.direction.x,
                        li.direction.y, li.direction.z, li.color.r, li.color.g, li.color.b,
                        li.intensity, li.range, li.inner_spot_angle_deg, li.spot_angle_deg,
                        static_cast<uint32_t>(li.culling_mask));
        }
        for (const auto& ci : active_cams) {
            const auto* cgo = ci.cam ? ci.cam->owner_go : nullptr;
            const auto* pgo = (cgo && cgo->transform && cgo->transform->parent)
                                  ? cgo->transform->parent->owner_go
                                  : nullptr;
            std::printf("  [CAM] \"%s\" id=%d go_id=%d parent=\"%s\" type=%d depth=%.1f mask=0x%x "
                        "ortho=%d sz=%.2f pos=(%.2f,%.2f) rect=(%.2f,%.2f,%.2f,%.2f) "
                        "rt=\"%s\"(%dx%d)\n",
                        cgo ? cgo->name_utf8.c_str() : "?", ci.cam ? ci.cam->instance_id : 0,
                        cgo ? cgo->instance_id : 0, pgo ? pgo->name_utf8.c_str() : "",
                        ci.cam ? ci.cam->cam_type : 0, ci.depth,
                        static_cast<uint32_t>(ci.culling_mask), ci.ortho ? 1 : 0, ci.ortho_size,
                        ci.cx, ci.cy, ci.cam ? ci.cam->cam_rect.x : 0.0f,
                        ci.cam ? ci.cam->cam_rect.y : 0.0f, ci.cam ? ci.cam->cam_rect.width : 1.0f,
                        ci.cam ? ci.cam->cam_rect.height : 1.0f,
                        (ci.cam && ci.cam->cam_target_texture)
                            ? ci.cam->cam_target_texture->name_utf8.c_str()
                            : "",
                        (ci.cam && ci.cam->cam_target_texture) ? ci.cam->cam_target_texture->rt_width
                                                               : 0,
                        (ci.cam && ci.cam->cam_target_texture)
                            ? ci.cam->cam_target_texture->rt_height
                            : 0);
        }
        for (const auto& wm : world_meshes) {
            float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f;
            if (wm.positions) {
                for (const auto& p : *wm.positions) {
                    const float tx = static_cast<float>(wm.world.m[0] * p.x + wm.world.m[4] * p.y +
                                                        wm.world.m[8] * p.z + wm.world.m[12]);
                    const float ty = static_cast<float>(wm.world.m[1] * p.x + wm.world.m[5] * p.y +
                                                        wm.world.m[9] * p.z + wm.world.m[13]);
                    min_x = std::min(min_x, tx);
                    max_x = std::max(max_x, tx);
                    min_y = std::min(min_y, ty);
                    max_y = std::max(max_y, ty);
                }
            }
            const std::string mprops = bridge_.format_material_props(wm.mat);
            std::printf("  [WM] go=\"%s\" mat=\"%s\"(id=%d) tex=\"%s\"(cid=%d,%dx%d) cam=\"%s\" "
                        "sort=(%d,%d) pos=(%.2f,%.2f,%.2f) wb=(%.2f..%.2f,%.2f..%.2f) op=%.2f "
                        "col=(%.2f,%.2f,%.2f,%.2f) props=%s\n",
                        (wm.mr && wm.mr->owner_go) ? wm.mr->owner_go->name_utf8.c_str() : "<imm>",
                        wm.mat ? wm.mat->name_utf8.c_str() : "", wm.mat ? wm.mat->instance_id : 0,
                        wm.tex ? wm.tex->name_utf8.c_str() : "", wm.tex ? wm.tex->class_id : 0,
                        wm.tex ? wm.tex->rt_width : 0, wm.tex ? wm.tex->rt_height : 0,
                        (wm.cam.cam && wm.cam.cam->owner_go)
                            ? wm.cam.cam->owner_go->name_utf8.c_str()
                            : "?",
                        wm.sorting_layer_id, wm.sort_order, static_cast<float>(wm.world.m[12]),
                        static_cast<float>(wm.world.m[13]), static_cast<float>(wm.world.wz()),
                        min_x, max_x, min_y, max_y, wm.opacity, wm.color.r, wm.color.g, wm.color.b,
                        wm.color.a, mprops.c_str());
        }
        for (const auto& up : bridge_.objects()) {
            const auto* go = up.get();
            if (!go || go->class_id != 1 || !is_hierarchy_active(go)) continue;
            const bool interesting =
                (go->name_utf8.find("Mask") != std::string::npos ||
                 go->name_utf8.find("Border") != std::string::npos ||
                 go->name_utf8.find("Split") != std::string::npos);
            bool has_smask = false;
            for (const auto* c : go->components) {
                if (c && (c->class_id == 331 ||
                          c->script_full_name.find("MaskingRectangle") != std::string::npos)) {
                    has_smask = true;
                    break;
                }
            }
            if (!interesting && !has_smask) continue;
            float wx = 0, wy = 0, wz = 0, sx = 1, sy = 1, rot = 0;
            compute_world_trs_2d(go, wx, wy, wz, sx, sy, rot);
            const auto* pgo = (go->transform && go->transform->parent)
                                  ? go->transform->parent->owner_go
                                  : nullptr;
            std::printf("  [WORLD-MASK-GO] \"%s\" id=%d parent=\"%s\" layer=%d pos=(%.2f,%.2f,%.2f) "
                        "sc=(%.2f,%.2f) rot=%.1f comps=[",
                        go->name_utf8.c_str(), go->instance_id,
                        pgo ? pgo->name_utf8.c_str() : "", go->layer, wx, wy, wz, sx, sy, rot);
            for (const auto* c : go->components) {
                if (!c) continue;
                std::printf("cid=%d(en=%d,scr=\"%s\"", c->class_id, c->enabled ? 1 : 0,
                            c->script_full_name.c_str());
                if (!c->renderer_materials.empty() && c->renderer_materials[0]) {
                    const auto* m = c->renderer_materials[0];
                    std::printf(",mat=\"%s\"%s", m->name_utf8.c_str(),
                                bridge_.format_material_props(m).c_str());
                }
                if (c->class_id == 212) {
                    std::printf(",sr_mode=%d,sr_sz=(%.2f,%.2f),sp=\"%s\"", c->sr_draw_mode,
                                c->sr_size.x, c->sr_size.y,
                                c->sr_sprite ? c->sr_sprite->name_utf8.c_str() : "");
                } else if (c->class_id == 331) {
                    std::printf(",sm_sp=\"%s\"(%.0fx%.0f,ppu=%.0f,builtin=%d,cut=%.2f)",
                                c->sr_sprite ? c->sr_sprite->name_utf8.c_str() : "",
                                c->sr_sprite ? c->sr_sprite->sprite_rect.width : 0.0f,
                                c->sr_sprite ? c->sr_sprite->sprite_rect.height : 0.0f,
                                c->sr_sprite ? c->sr_sprite->sprite_pixels_to_units : 0.0f,
                                c->sr_builtin_white_sprite ? 1 : 0, c->sm_alpha_cutoff);
                }
                std::printf(") ");
            }
            std::printf("]\n");
        }
        for (const auto& up : bridge_.objects()) {
            const auto* sr = up.get();
            if (!sr || sr->class_id != 212 || !sr->renderer_enabled || !sr->owner_go ||
                !is_hierarchy_active(sr->owner_go)) {
                continue;
            }
            float wx = 0, wy = 0, wz = 0, sx = 1, sy = 1, rot = 0;
            compute_world_trs_2d(sr->owner_go, wx, wy, wz, sx, sy, rot);
            const auto* srmat = bridge_.get_renderer_material(sr);
            const auto* srsp = (sr->sr_sprite && sr->sr_sprite->class_id == 213)
                                   ? sr->sr_sprite
                                   : nullptr;
            const int32_t srfmt =
                (srsp && srsp->sprite_texture) ? srsp->sprite_texture->tex_unity_format : 0;
            std::printf("  [SR] go=\"%s\" layer=%d sort=(%d,%d) pos=(%.2f,%.2f,%.2f) sc=(%.2f,%.2f) "
                        "sz=(%.2f,%.2f) has_sz=%d builtin=%d mask=%d sp=\"%s\" fmt=%d "
                        "mat=\"%s\" sh=\"%s\" sh_blend=%d col=(%.2f,%.2f,%.2f,%.2f)\n",
                        sr->owner_go->name_utf8.c_str(), sr->owner_go->layer, sr->sorting_layer_id,
                        sr->sorting_order, wx, wy, wz, sx, sy, sr->sr_size.x, sr->sr_size.y,
                        sr->sr_has_size ? 1 : 0, sr->sr_builtin_white_sprite ? 1 : 0,
                        sr->sr_mask_interaction,
                        sr->sr_sprite ? sr->sr_sprite->name_utf8.c_str() : "", srfmt,
                        srmat ? srmat->name_utf8.c_str() : "",
                        srmat ? srmat->mat_shader_name.c_str() : "",
                        srmat ? srmat->mat_blend_mode : 0, sr->sr_color.r, sr->sr_color.g,
                        sr->sr_color.b, sr->sr_color.a);
        }
        if (diag.diag_go_name == "*") {
            render_ui_canvases(backend, host, vw, vh, rt_w, rt_h, frame_idx, root_canvases, {},
                               nullptr, stats, diag, ~0u, nullptr, false, true, nullptr,
                               reinterpret_cast<const NativeAssetObject*>(static_cast<uintptr_t>(1)));
        } else if (const auto* target = bridge_.find_go_by_name(std::string(diag.diag_go_name))) {
            if (target->transform && target->transform->class_id == 4) {
                auto dump_3d = [&](auto&& self, const NativeAssetObject* g, int d) -> void {
                    if (!g || d > 16) return;
                    const Mat4d wm = compute_world_mat4d(g);
                    std::printf("[GO3D]%*s \"%s\" act=%d layer=%d pos=(%.2f,%.2f,%.2f) "
                                "lpos=(%.2f,%.2f,%.2f) lsc=(%.2f,%.2f,%.2f) comps=[",
                                d * 2, "", g->name_utf8.c_str(), g->active_self ? 1 : 0, g->layer,
                                wm.m[12], wm.m[13], wm.m[14],
                                g->transform ? g->transform->local_position.x : 0.0f,
                                g->transform ? g->transform->local_position.y : 0.0f,
                                g->transform ? g->transform->local_position.z : 0.0f,
                                g->transform ? g->transform->local_scale.x : 1.0f,
                                g->transform ? g->transform->local_scale.y : 1.0f,
                                g->transform ? g->transform->local_scale.z : 1.0f);
                    for (const auto* c : g->components) {
                        if (!c) continue;
                        std::printf("cid=%d(en=%d", c->class_id, c->enabled ? 1 : 0);
                        if (!c->script_full_name.empty()) {
                            std::printf(",scr=\"%s\"", c->script_full_name.c_str());
                        }
                        if (c->class_id == 33) {
                            const auto* mn = bridge_.find_mesh_filter_mesh(g);
                            const auto* md = mn ? bridge_.get_mesh_data(mn) : nullptr;
                            std::printf(",mesh=\"%s\"(v=%zu,i=%zu,sub=%zu)",
                                        mn ? mn->name_utf8.c_str() : "",
                                        md ? md->positions.size() : 0u,
                                        md ? md->indices.size() : 0u,
                                        md ? md->sub_meshes.size() : 0u);
                        } else if (c->class_id == 23) {
                            std::printf(",ren=%d,mats=%zu", c->renderer_enabled ? 1 : 0,
                                        c->renderer_materials.size());
                            for (const auto* m : c->renderer_materials) {
                                if (m) std::printf("[\"%s\"]", m->name_utf8.c_str());
                            }
                        } else if (c->class_id == 137) {
                            std::printf(",skinned,mats=%zu", c->renderer_materials.size());
                        }
                        std::printf(") ");
                    }
                    std::printf("]\n");
                    if (g->transform) {
                        for (const auto* ch : g->transform->children) {
                            if (ch && ch->owner_go) self(self, ch->owner_go, d + 1);
                        }
                    }
                };
                dump_3d(dump_3d, target, 0);
            } else {
                render_ui_canvases(backend, host, vw, vh, rt_w, rt_h, frame_idx, root_canvases, {},
                                   nullptr, stats, diag, ~0u, nullptr, false, true, nullptr,
                                   target);
            }
        }
    }

    return stats;
}

void PlayerFrameRenderer::render_ui_canvases(
    RenderBackend& backend, proscenia_script_host_t* host, float vw, float vh, uint32_t rt_w,
    uint32_t rt_h, int frame_idx, const std::vector<RootCanvasItem>& root_canvases,
    const std::function<void(const RootCanvasItem*)>& draw_world_before_canvas,
    std::vector<UiHitEntry>* out_ui_hits, PlayerFrameStats& stats, const PlayerFrameDiag& diag,
    uint32_t cull_mask,
    const std::unordered_map<const NativeAssetObject*, TextureHandle>* pre_ui_masks,
    bool allow_inline_mask_rt, bool use_hw_scissor,
    std::vector<PreUiMaskRequest>* collect_masks_only, const NativeAssetObject* dump_only_go) {
    const bool masks_only = (collect_masks_only != nullptr);
    const bool dump_all_canvases =
        (dump_only_go == reinterpret_cast<const NativeAssetObject*>(static_cast<uintptr_t>(1)));
    const bool dump_single_go = (dump_only_go != nullptr && !dump_all_canvases);

    std::vector<UiQuadItem> ui_quads;
    std::vector<Rect> scissor_stack;
    std::vector<TextureHandle> ui_mask_stack;
    const Rect root_rect{0.0f, 0.0f, vw, vh};
    float ui_scale = vh / 1080.0f;
    float canvas_ref_ppu = 100.0f;

    auto current_scissor = [&]() -> const Rect& {
        return scissor_stack.empty() ? root_rect : scissor_stack.back();
    };
    auto is_full_viewport = [&](const Rect& r) noexcept -> bool {
        return r.x <= 0.5f && r.y <= 0.5f && (r.x + r.width) >= vw - 0.5f &&
               (r.y + r.height) >= vh - 0.5f;
    };
    auto apply_hw_scissor = [&](const Rect* r) {
        if (!use_hw_scissor) return;
        if (r && is_full_viewport(*r)) {
            backend.set_scissor_rect(nullptr);
        } else {
            backend.set_scissor_rect(r);
        }
    };
    auto flush_ui_quads = [&]() {
        if (!ui_quads.empty()) {
            stats.ui_quads += ui_quads.size();
            submit_ui_quads(backend, ui_quads);
            ui_quads.clear();
        }
    };
    auto is_graphic_maskable = [&](const NativeAssetObject& comp) -> bool {
        if (!host || !host->vtable || !host->vtable->resolve_handle ||
            !host->vtable->get_field_bytes || comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            return true;
        }
        proscenia_vm_object_t gobj = PROSCENIA_VM_HANDLE_NULL;
        uint8_t maskable = 1u;
        size_t msz = 0u;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &gobj) == PROSCENIA_SCRIPT_OK &&
            gobj != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->get_field_bytes(host, gobj, "m_Maskable", &maskable, sizeof(maskable),
                                          &msz) == PROSCENIA_SCRIPT_OK &&
            msz == sizeof(maskable)) {
            return maskable != 0u;
        }
        return true;
    };
    auto is_graphic_raycast_target = [&](const NativeAssetObject& comp) -> bool {
        if (!host || !host->vtable || !host->vtable->resolve_handle ||
            !host->vtable->get_field_bytes || comp.gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            return comp.ui_raycast_target;
        }
        proscenia_vm_object_t gobj = PROSCENIA_VM_HANDLE_NULL;
        uint8_t rt = comp.ui_raycast_target ? 1u : 0u;
        size_t rsz = 0u;
        if (host->vtable->resolve_handle(host, comp.gc_handle, &gobj) == PROSCENIA_SCRIPT_OK &&
            gobj != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->get_field_bytes(host, gobj, "m_RaycastTarget", &rt, sizeof(rt), &rsz) ==
                PROSCENIA_SCRIPT_OK &&
            rsz == sizeof(rt)) {
            return rt != 0u;
        }
        return comp.ui_raycast_target;
    };

    std::unordered_map<const NativeAssetObject*, Vec2> pref_memo;
    auto measure_preferred = [&](auto&& fn, const NativeAssetObject* go, const Rect& fallback_rect,
                                 int depth, bool allow_child_fallback = true,
                                 bool allow_image_pref = true) -> Vec2 {
        if (!go || !go->active_self || depth > 20 || !go->transform ||
            go->transform->class_id != 224) {
            return Vec2{0.0f, 0.0f};
        }
        if (allow_child_fallback) {
            if (auto it = pref_memo.find(go); it != pref_memo.end()) return it->second;
        }
        const auto* tr = go->transform;
        const LayoutElementSpec le = get_game_object_layout_element(go);
        const LayoutGroupSpec* lg = nullptr;
        const NativeAssetObject* txt_comp = nullptr;
        const NativeAssetObject* img_comp = nullptr;
        bool has_custom_le = false;
        for (const auto* c : go->components) {
            if (!c || !c->enabled) continue;
            if (c->layout_group.kind != LayoutGroupKind::None) lg = &c->layout_group;
            if (c->ui_has_text && !txt_comp) txt_comp = c;
            if (c->ui_has_graphic && !c->ui_is_raw_image && !img_comp) img_comp = c;
            if (c->is_custom_layout_element) has_custom_le = true;
        }
        const bool stretched_x = std::fabs(tr->anchor_max.x - tr->anchor_min.x) > 1e-4f;
        const bool stretched_y = std::fabs(tr->anchor_max.y - tr->anchor_min.y) > 1e-4f;
        const Rect nat = compute_rect_transform_scaled(tr, fallback_rect, ui_scale, ui_scale);

        float pw = 0.0f;
        float ph = 0.0f;
        if (lg) {
            std::vector<Vec2> c_sizes;
            for (const auto* ch_tr : tr->children) {
                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                    ch_tr->class_id != 224) {
                    continue;
                }
                if (get_game_object_layout_element(ch_tr->owner_go).ignore_layout) continue;
                c_sizes.push_back(fn(fn, ch_tr->owner_go, fallback_rect, depth + 1));
            }
            const float pl = lg->padding_left * ui_scale;
            const float pr = lg->padding_right * ui_scale;
            const float pt = lg->padding_top * ui_scale;
            const float pb = lg->padding_bottom * ui_scale;
            const float sp = lg->spacing * ui_scale;
            if (lg->kind == LayoutGroupKind::Vertical) {
                float max_w = 0.0f, sum_h = 0.0f;
                for (const auto& cs : c_sizes) {
                    max_w = std::max(max_w, cs.x);
                    sum_h += cs.y;
                }
                const float gaps =
                    c_sizes.size() > 1u ? sp * static_cast<float>(c_sizes.size() - 1u) : 0.0f;
                pw = pl + pr + max_w;
                ph = pt + pb + sum_h + gaps;
            } else if (lg->kind == LayoutGroupKind::Horizontal) {
                float sum_w = 0.0f, max_h = 0.0f;
                for (const auto& cs : c_sizes) {
                    sum_w += cs.x;
                    max_h = std::max(max_h, cs.y);
                }
                const float gaps =
                    c_sizes.size() > 1u ? sp * static_cast<float>(c_sizes.size() - 1u) : 0.0f;
                pw = pl + pr + sum_w + gaps;
                ph = pt + pb + max_h;
            } else if (lg->kind == LayoutGroupKind::Grid) {
                const float cw = std::max(1.0f, lg->cell_size.x * ui_scale);
                const float ch = std::max(1.0f, lg->cell_size.y * ui_scale);
                const float sx = lg->grid_spacing.x * ui_scale;
                const float sy = lg->grid_spacing.y * ui_scale;
                const size_t n = c_sizes.size();
                if (n > 0) {
                    size_t cols = 1;
                    if (lg->constraint == 1 && lg->constraint_count > 0) {
                        cols = static_cast<size_t>(lg->constraint_count);
                    } else if (lg->constraint == 2 && lg->constraint_count > 0) {
                        const size_t rows = static_cast<size_t>(lg->constraint_count);
                        cols = (n + rows - 1u) / rows;
                    } else {
                        const float avail_w = std::max(cw, fallback_rect.width - pl - pr);
                        cols = static_cast<size_t>(
                            std::max(1.0f, std::floor((avail_w + sx) / (cw + sx))));
                    }
                    const size_t rows = (n + cols - 1u) / cols;
                    pw = pl + pr + static_cast<float>(cols) * cw +
                         static_cast<float>(cols - 1u) * sx;
                    ph = pt + pb + static_cast<float>(rows) * ch +
                         static_cast<float>(rows - 1u) * sy;
                } else {
                    pw = pl + pr;
                    ph = pt + pb;
                }
            }
        } else if (txt_comp) {
            const std::string live = bridge_.read_live_ui_text(host, *txt_comp);
            const float live_fs = bridge_.read_live_ui_font_size(host, *txt_comp);
            float margin_h = 0.0f;
            float margin_v = 0.0f;
            if (is_tmp_text_component(*txt_comp) && host && host->vtable &&
                host->vtable->resolve_handle && host->vtable->get_field_bytes &&
                txt_comp->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t tobj = PROSCENIA_VM_HANDLE_NULL;
                Vec4 margin{0.0f, 0.0f, 0.0f, 0.0f};
                size_t msz = 0;
                if (host->vtable->resolve_handle(host, txt_comp->gc_handle, &tobj) ==
                        PROSCENIA_SCRIPT_OK &&
                    tobj != PROSCENIA_VM_HANDLE_NULL &&
                    host->vtable->get_field_bytes(host, tobj, "m_margin", &margin, sizeof(margin),
                                                  &msz) == PROSCENIA_SCRIPT_OK &&
                    msz == sizeof(margin)) {
                    margin_h = std::max(0.0f, (margin.x + margin.z) * ui_scale);
                    margin_v = std::max(0.0f, (margin.y + margin.w) * ui_scale);
                }
            }
            const float outer_tw =
                (fallback_rect.width > 32.0f)
                    ? fallback_rect.width
                    : ((!stretched_x && tr->size_delta.x > 16.0f) ? (tr->size_delta.x * ui_scale)
                                                                  : 0.0f);
            const float max_tw = (outer_tw > margin_h + 16.0f) ? (outer_tw - margin_h) : 0.0f;
            const Vec2 tsz = measure_text(live, live_fs * ui_scale, max_tw,
                                          bridge_.read_live_ui_font(host, *txt_comp));
            const float pref_w = tsz.x + margin_h;
            const float pref_h = tsz.y + margin_v;
            pw = (!stretched_x && tr->size_delta.x > 1.0f) ? std::max(nat.width, pref_w) : pref_w;
            ph = (!stretched_y && tr->size_delta.y > 1.0f) ? std::max(nat.height, pref_h) : pref_h;
        } else if (has_custom_le) {
            // Custom ILayoutElement (e.g. LayoutElement subclass or dynamic layout provider):
            // managed CanvasUpdateRegistry / ContentSizeFitter already baked its preferred size
            // into RectTransform, so trust `nat` instead of falling back to an Image sprite size.
            pw = nat.width;
            ph = nat.height;
        } else if (allow_image_pref && img_comp) {
            const auto* sp = bridge_.read_live_ui_sprite(host, *img_comp);
            const Vec2 isz = compute_image_preferred_size(sp, canvas_ref_ppu, ui_scale);
            if (isz.x > 0.5f && isz.y > 0.5f) {
                pw = isz.x;
                ph = isz.y;
            }
        } else if (allow_child_fallback) {
            float max_cw = 0.0f, max_ch = 0.0f;
            bool has_child = false;
            for (const auto* ch_tr : tr->children) {
                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                    ch_tr->class_id != 224) {
                    continue;
                }
                has_child = true;
                const Vec2 cs = fn(fn, ch_tr->owner_go, fallback_rect, depth + 1, true);
                max_cw = std::max(max_cw, cs.x);
                max_ch = std::max(max_ch, cs.y);
            }
            pw = (!stretched_x && tr->size_delta.x > 1.0f)
                     ? nat.width
                     : (tr->size_delta.x > 1.0f ? tr->size_delta.x * ui_scale : 0.0f);
            ph = (!stretched_y && tr->size_delta.y > 1.0f)
                     ? nat.height
                     : (tr->size_delta.y > 1.0f ? tr->size_delta.y * ui_scale : 0.0f);
            if (pw < 1.0f && has_child) pw = max_cw;
            if (ph < 1.0f && has_child) ph = max_ch;
        }

        if (le.has_element) {
            if (le.preferred_width >= 0.0f) pw = le.preferred_width * ui_scale;
            if (le.preferred_height >= 0.0f) ph = le.preferred_height * ui_scale;
            if (le.min_width >= 0.0f) pw = std::max(pw, le.min_width * ui_scale);
            if (le.min_height >= 0.0f) ph = std::max(ph, le.min_height * ui_scale);
        }
        const Vec2 result{std::max(0.0f, pw), std::max(0.0f, ph)};
        if (allow_child_fallback) pref_memo.emplace(go, result);
        return result;
    };

    std::vector<DeferredOverlayCanvas> deferred_overlays;
    size_t canvas_hits_start = 0;
    const uint64_t ui_gen =
        (!masks_only && !dump_all_canvases && !dump_single_go && out_ui_hits != nullptr)
            ? bridge_.next_ui_layout_gen()
            : 0u;
    int32_t next_canvas_render_order = 0;
    int32_t next_abs_depth = 0;
    int32_t next_rel_depth = 0;
    float cur_cam_depth = 0.0f;
    int32_t cur_sorting_layer_id = 0;
    if (ui_gen != 0u) {
        for (const auto& up : bridge_.objects()) {
            const auto* o = up.get();
            if (!o) continue;
            if (o->class_id == 222) {
                o->cr_absolute_depth = -1;
                o->cr_relative_depth = -1;
            } else if (o->class_id == 223) {
                o->canvas_render_order = -1;
            }
        }
    }

    auto walk_ui = [&](auto&& fn, const NativeAssetObject* go, const Rect& parent_rect,
                       float parent_alpha, bool parent_interactable, bool parent_blocks,
                       const Rect* override_rect, float accum_rot, int depth, bool dump_tree,
                       bool inside_interactive, bool allow_override_canvas, float parent_sx,
                       float parent_sy, bool parent_flip_x, bool parent_flip_y) -> void {
        if (!go || !go->active_self || depth > 24) return;
        const NativeAssetObject* tr = go->transform;
        if (!tr || (tr->class_id != 224 && tr->class_id != 4)) return;
        if (depth > 0 && (std::fabs(tr->local_scale.x) < 1e-4f ||
                          std::fabs(tr->local_scale.y) < 1e-4f)) {
            return;
        }
        // In Unity UGUI, a plain Transform (class_id=4) placed inside a Canvas hierarchy acts as
        // a pass-through grouping node: descendant RectTransforms anchor against the nearest
        // ancestor RectTransform while still honoring activeSelf, localScale, and CanvasGroup.
        if (tr->class_id == 4) {
            if (depth == 0) return;
            float eff_alpha = parent_alpha;
            bool eff_interact = parent_interactable;
            bool eff_blocks = parent_blocks;
            for (const auto* comp : go->components) {
                if (!comp) continue;
                if (comp->class_id == 223 && !comp->enabled && !dump_tree) return;
                if (comp->enabled && comp->class_id == 225) {
                    eff_alpha = combine_canvas_group_alpha(eff_alpha, comp->canvas_alpha,
                                                           comp->canvas_ignore_parent_groups);
                    eff_interact = comp->canvas_ignore_parent_groups
                                       ? comp->canvas_interactable
                                       : (eff_interact && comp->canvas_interactable);
                    eff_blocks = comp->canvas_ignore_parent_groups
                                     ? comp->canvas_blocks_raycasts
                                     : (eff_blocks && comp->canvas_blocks_raycasts);
                }
            }
            if (eff_alpha <= 0.01f && (!eff_blocks || !out_ui_hits || masks_only) && !dump_tree) {
                return;
            }
            if (dump_tree && depth <= 9) {
                std::string indent(static_cast<size_t>(depth * 2), ' ');
                std::printf("[GO-DUMP] %s\"%s\" [Transform pass-through] ls=(%.2f,%.2f) ea=%.2f\n",
                            indent.c_str(), go->name_utf8.c_str(), tr->local_scale.x,
                            tr->local_scale.y, eff_alpha);
            }
            const auto children_snapshot = tr->children;
            for (const auto* ch_tr : children_snapshot) {
                if (ch_tr && ch_tr->owner_go) {
                    fn(fn, ch_tr->owner_go, parent_rect, eff_alpha, eff_interact, eff_blocks,
                       nullptr, accum_rot, depth + 1, dump_tree, inside_interactive, false,
                       parent_sx, parent_sy, parent_flip_x, parent_flip_y);
                }
            }
            return;
        }

        if (depth > 0 && !dump_tree && !allow_override_canvas) {
            const auto comps_snapshot = go->components;
            for (const auto* comp : comps_snapshot) {
                if (comp && comp->class_id == 223 && comp->enabled &&
                    comp->canvas_override_sorting) {
                    const Rect ov_rect =
                        override_rect
                            ? *override_rect
                            : compute_rect_transform_scaled(tr, parent_rect, parent_sx, parent_sy);
                    deferred_overlays.push_back(DeferredOverlayCanvas{
                        go, parent_rect, ov_rect, comp->canvas_sorting_order, parent_alpha,
                        parent_interactable, parent_blocks, accum_rot, parent_sx, parent_sy,
                        parent_flip_x, parent_flip_y, cur_cam_depth, cur_sorting_layer_id});
                    return;
                }
            }
        }

        float eff_alpha = parent_alpha;
        bool eff_interact = parent_interactable;
        bool eff_blocks = parent_blocks;
        bool has_mask = false;
        bool show_mask_graphic = true;
        bool has_rect_mask_2d = false;
        const NativeAssetObject* rect_mask_2d_comp = nullptr;
        bool go_has_button = false;
        bool go_has_canvas = false;
        bool go_has_disabled_canvas = false;
        bool go_has_any_raycaster = false;
        bool go_has_enabled_raycaster = false;
        const NativeAssetObject* go_enabled_canvas = nullptr;
        const NativeAssetObject* go_cr_comp = nullptr;
        bool go_has_enabled_graphic = false;
        bool cr_cull = false;
        float cr_alpha = 1.0f;
        Color cr_color{1.0f, 1.0f, 1.0f, 1.0f};
        const LayoutGroupSpec* active_layout = nullptr;
        int32_t fit_h = 0, fit_v = 0;

        for (const auto* comp : go->components) {
            if (!comp) continue;
            if (comp->class_id == 223 && !comp->enabled) {
                go_has_disabled_canvas = true;
                continue;
            }
            if (comp->class_id == 114 &&
                comp->script_full_name == "UnityEngine.UI.GraphicRaycaster") {
                go_has_any_raycaster = true;
                if (comp->enabled) go_has_enabled_raycaster = true;
            }
            if (!comp->enabled) continue;
            if (comp->class_id == 223) {
                go_has_canvas = true;
                go_enabled_canvas = comp;
            }
            if (comp->class_id == 222) {
                go_cr_comp = comp;
                cr_cull = comp->cr_cull;
                cr_alpha = comp->cr_alpha;
                cr_color = comp->cr_color;
            }
            if (comp->ui_has_graphic || comp->ui_has_text) {
                go_has_enabled_graphic = true;
            }
            if (comp->class_id == 225) {
                eff_alpha = combine_canvas_group_alpha(eff_alpha, comp->canvas_alpha,
                                                       comp->canvas_ignore_parent_groups);
                eff_interact = comp->canvas_ignore_parent_groups
                                   ? comp->canvas_interactable
                                   : (eff_interact && comp->canvas_interactable);
                eff_blocks = comp->canvas_ignore_parent_groups
                                 ? comp->canvas_blocks_raycasts
                                 : (eff_blocks && comp->canvas_blocks_raycasts);
            }
            if (comp->ui_has_mask) {
                has_mask = true;
                show_mask_graphic = show_mask_graphic && comp->ui_show_mask_graphic;
            }
            if (comp->ui_has_rect_mask_2d) {
                has_rect_mask_2d = true;
                rect_mask_2d_comp = comp;
            }
            if (comp->content_fit_h != 0) fit_h = comp->content_fit_h;
            if (comp->content_fit_v != 0) fit_v = comp->content_fit_v;
            if (comp->layout_group.kind != LayoutGroupKind::None) {
                active_layout = &comp->layout_group;
            }
            if (comp->is_button || comp->is_toggle || comp->is_dropdown || comp->is_slider ||
                comp->is_pointer_handler) {
                go_has_button = true;
            }
        }
        // Per Unity Canvas & CanvasGroup documentation:
        // - Canvas.enabled == false disables both rendering and GraphicRaycaster hit-testing.
        // - CanvasGroup.alpha == 0 hides visuals, but elements retain interactability and
        //   raycast participation while blocksRaycasts == true (e.g. hover-highlighted buttons).
        if (go_has_disabled_canvas && !dump_tree) return;
        if (go_has_any_raycaster && !go_has_enabled_raycaster) {
            eff_blocks = false;
        }
        if (eff_alpha <= 0.01f && (!eff_blocks || !out_ui_hits || masks_only) && !dump_tree) return;

        Rect rect = override_rect
                        ? *override_rect
                        : compute_rect_transform_scaled(tr, parent_rect, parent_sx, parent_sy);
        if (active_layout || fit_h != 0 || fit_v != 0) {
            const Vec2 pref = measure_preferred(
                measure_preferred, go, parent_rect, depth, /*allow_child_fallback=*/false,
                /*allow_image_pref=*/(fit_h == 2 || fit_v == 2 || active_layout != nullptr));
            if ((fit_h != 0 || (active_layout && rect.width < 1.0f)) && pref.x > 0.5f) {
                const float dw = pref.x - rect.width;
                rect.x -= dw * tr->pivot.x;
                rect.width = pref.x;
            }
            if ((fit_v != 0 || (active_layout && rect.height < 1.0f)) && pref.y > 0.5f) {
                const float dh = pref.y - rect.height;
                rect.y -= dh * (1.0f - tr->pivot.y);
                rect.height = pref.y;
            }
        }
        float eff_sx = parent_sx;
        float eff_sy = parent_sy;
        bool eff_flip_x = parent_flip_x;
        bool eff_flip_y = parent_flip_y;
        if (depth > 0) {
            const UiTransformScaleResult scaled = apply_ui_rect_local_scale(
                rect, parent_rect, tr->pivot, tr->local_scale, parent_flip_x, parent_flip_y);
            rect = scaled.rect;
            eff_flip_x = scaled.flip_x;
            eff_flip_y = scaled.flip_y;
            if (std::fabs(tr->local_scale.x - 1.0f) > 1e-3f ||
                std::fabs(tr->local_scale.y - 1.0f) > 1e-3f) {
                eff_sx *= std::fabs(tr->local_scale.x);
                eff_sy *= std::fabs(tr->local_scale.y);
            }
        }
        const float local_rot = quat_to_screen_rotation_rad(tr->local_rotation);
        const float signed_local_rot = (parent_flip_x != parent_flip_y) ? -local_rot : local_rot;
        // Rotate around this RectTransform's own pivot first so asymmetric-pivot elements
        // (e.g. NodeMap PathLines with pivot=(0, 0.5)) swing around their anchor endpoint
        // rather than their geometric center.
        if (depth > 0 && std::fabs(signed_local_rot) > 1e-4f) {
            const float piv_x = eff_flip_x ? (1.0f - tr->pivot.x) : tr->pivot.x;
            const float piv_y = eff_flip_y ? tr->pivot.y : (1.0f - tr->pivot.y);
            if (std::fabs(piv_x - 0.5f) > 1e-4f || std::fabs(piv_y - 0.5f) > 1e-4f) {
                const float px = rect.x + rect.width * piv_x;
                const float py = rect.y + rect.height * piv_y;
                const float cx = rect.x + rect.width * 0.5f;
                const float cy = rect.y + rect.height * 0.5f;
                const float dx = cx - px;
                const float dy = cy - py;
                const float c = std::cos(signed_local_rot);
                const float s = std::sin(signed_local_rot);
                rect.x = (px + dx * c - dy * s) - rect.width * 0.5f;
                rect.y = (py + dx * s + dy * c) - rect.height * 0.5f;
            }
        }
        // When an ancestor RectTransform is rotated (e.g. tilted Smartphone pause menu), rotate
        // this child's position around its parent's pivot so corner buttons (e.g. top-right X)
        // stay anchored to the rotated bezel.
        if (depth > 0 && std::fabs(accum_rot) > 1e-4f && tr->parent && tr->parent->class_id == 224) {
            const float ppiv_x =
                parent_flip_x ? (1.0f - tr->parent->pivot.x) : tr->parent->pivot.x;
            const float ppiv_y =
                parent_flip_y ? tr->parent->pivot.y : (1.0f - tr->parent->pivot.y);
            const float ppx = parent_rect.x + parent_rect.width * ppiv_x;
            const float ppy = parent_rect.y + parent_rect.height * ppiv_y;
            const float cx = rect.x + rect.width * 0.5f;
            const float cy = rect.y + rect.height * 0.5f;
            const float dx = cx - ppx;
            const float dy = cy - ppy;
            const float c = std::cos(accum_rot);
            const float s = std::sin(accum_rot);
            const float rx = ppx + dx * c - dy * s;
            const float ry = ppy + dx * s + dy * c;
            rect.x = rx - rect.width * 0.5f;
            rect.y = ry - rect.height * 0.5f;
        }
        const float eff_rot = accum_rot + signed_local_rot;

        if (ui_gen != 0u && !dump_tree && !masks_only) {
            if (go_enabled_canvas) {
                go_enabled_canvas->canvas_render_order = next_canvas_render_order++;
            }
            tr->rt_last_screen_rect = rect;
            tr->rt_last_clipped_rect = intersect_rect(current_scissor(), rect);
            tr->rt_last_ui_scale = ui_scale;
            tr->rt_last_screen_rect_gen = ui_gen;
            if (go_cr_comp && !cr_cull && go_has_enabled_graphic) {
                go_cr_comp->cr_absolute_depth = next_abs_depth++;
                go_cr_comp->cr_relative_depth = next_rel_depth++;
            }
        }

        if (dump_tree && depth <= 9) {
            std::string indent(static_cast<size_t>(depth * 2), ' ');
            std::string info;
            const auto le = get_game_object_layout_element(go);
            if (le.has_element) {
                info += " [LE ign=" + std::to_string(le.ignore_layout ? 1 : 0) +
                        " p=" + std::to_string(static_cast<int>(le.preferred_width)) + "x" +
                        std::to_string(static_cast<int>(le.preferred_height)) +
                        " f=" + std::to_string(le.flexible_width) + "," +
                        std::to_string(le.flexible_height) + "]";
            }
            if (fit_h || fit_v) {
                info += " [CSF " + std::to_string(fit_h) + "," + std::to_string(fit_v) + "]";
            }
            if (has_mask) {
                info += " [Mask show=" + std::to_string(show_mask_graphic ? 1 : 0) + "]";
            }
            if (has_rect_mask_2d) info += " [RM2D]";
            for (const auto* c : go->components) {
                if (!c) continue;
                if (c->class_id == 223) {
                    info += c->enabled ? " [Canvas en=1]" : " [Canvas en=0]";
                }
                if (c->class_id == 95) info += " [Anim95]";
                if (c->class_id == 111) info += " [Anim111]";
                if (c->class_id == 225) {
                    info += " [CG a=" + std::to_string(c->canvas_alpha) +
                            " t=" + (c->canvas_alpha_touched ? "1" : "0") +
                            " i=" + (c->canvas_interactable ? "1" : "0") +
                            " br=" + (c->canvas_blocks_raycasts ? "1" : "0") + "]";
                }
                if (c->ui_has_graphic) {
                    const auto* dsp = c->ui_is_raw_image ? bridge_.read_live_ui_texture(host, *c)
                                                         : bridge_.read_live_ui_sprite(host, *c);
                    const auto dc = bridge_.read_live_ui_color(host, *c, false, false);
                    info += " [Img t=" + std::to_string(c->ui_image_type) +
                            " en=" + (c->enabled ? "1" : "0") +
                            " raw=" + (c->ui_is_raw_image ? "1" : "0") +
                            " pa=" + (c->ui_preserve_aspect ? "1" : "0") +
                            " rt=" + (is_graphic_raycast_target(*c) ? "1" : "0") +
                            " a=" + std::to_string(dc.a) +
                            " sp=\"" + (dsp ? dsp->name_utf8 : "") + "\"";
                    if (dsp && !c->ui_is_raw_image && dsp->class_id == 213) {
                        info += " sr=(" + std::to_string(static_cast<int>(dsp->sprite_rect.width)) +
                                "x" + std::to_string(static_cast<int>(dsp->sprite_rect.height)) +
                                "@" + std::to_string(static_cast<int>(dsp->sprite_pixels_to_units)) +
                                ")";
                    }
                    info += "]";
                }
                if (c->is_slider) {
                    float sv = -1.0f;
                    if (host && host->vtable && host->vtable->resolve_handle &&
                        host->vtable->get_field_bytes && c->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                        proscenia_vm_object_t so = PROSCENIA_VM_HANDLE_NULL;
                        size_t sg = 0;
                        if (host->vtable->resolve_handle(host, c->gc_handle, &so) ==
                                PROSCENIA_SCRIPT_OK &&
                            so) {
                            (void)host->vtable->get_field_bytes(host, so, "m_Value", &sv,
                                                                sizeof(sv), &sg);
                        }
                    }
                    info += " [Sld v=" + std::to_string(sv) +
                            " d=" + std::to_string(bridge_.get_slider_direction(host, *c)) + "]";
                }
                if (c->layout_group.kind != LayoutGroupKind::None) {
                    info += " [LG en=" + std::string(c->enabled ? "1" : "0") +
                            " k=" + std::to_string(static_cast<int>(c->layout_group.kind)) +
                            " cw=" + (c->layout_group.control_width ? "1" : "0") +
                            " ch=" + (c->layout_group.control_height ? "1" : "0") +
                            " ew=" + (c->layout_group.force_expand_width ? "1" : "0") +
                            " eh=" + (c->layout_group.force_expand_height ? "1" : "0") +
                            " pad=(" + std::to_string(static_cast<int>(c->layout_group.padding_left)) +
                            "," + std::to_string(static_cast<int>(c->layout_group.padding_right)) +
                            "," + std::to_string(static_cast<int>(c->layout_group.padding_top)) +
                            "," + std::to_string(static_cast<int>(c->layout_group.padding_bottom)) +
                            ")]";
                }
                if (c->content_fit_h != 0 || c->content_fit_v != 0) {
                    info += " [CSF_C en=" + std::string(c->enabled ? "1" : "0") + " " +
                            std::to_string(c->content_fit_h) + "," +
                            std::to_string(c->content_fit_v) + "]";
                }
                if (c->class_id == 114 && !c->ui_has_graphic && !c->ui_has_text &&
                    c->layout_group.kind == LayoutGroupKind::None && c->content_fit_h == 0 &&
                    c->content_fit_v == 0 && !c->script_full_name.empty()) {
                    info += " [MB:" + c->script_full_name +
                            (c->enabled ? "" : ":OFF") + "]";
                }
                if (c->is_button) {
                    info += " [Btn en=" + std::string(c->enabled ? "1" : "0") +
                            " i=" + (bridge_.is_selectable_interactable(host, c) ? "1" : "0") + "]";
                }
                if (c->is_toggle) info += " [Tgl]";
                if (c->is_dropdown) info += " [Drp]";
                if (c->ui_has_text) {
                    const bool dt = is_tmp_text_component(*c);
                    const auto* df = bridge_.read_live_ui_font(host, *c);
                    const float dfs = bridge_.read_live_ui_font_size(host, *c);
                    const auto dcol = bridge_.read_live_ui_color(host, *c, true, dt);
                    int32_t dmv = -1;
                    float drp = -1.0f;
                    Vec4 dmargin{0.0f, 0.0f, 0.0f, 0.0f};
                    float dpw = -1.0f, dph = -1.0f;
                    uint8_t dauto = 0;
                    float dfmin = 0.0f, dfmax = 0.0f;
                    uint8_t dww = 1;
                    int32_t dtwm = -1, dovf = -1;
                    uint8_t dmaskable = 1;
                    if (host && host->vtable && c->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                        host->vtable->resolve_handle) {
                        proscenia_vm_object_t to = PROSCENIA_VM_HANDLE_NULL;
                        if (host->vtable->resolve_handle(host, c->gc_handle, &to) ==
                                PROSCENIA_SCRIPT_OK &&
                            to) {
                            if (host->vtable->get_field_bytes) {
                                size_t got = 0;
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_maxVisibleCharacters", &dmv, sizeof(dmv), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_margin", &dmargin, sizeof(dmargin), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_preferredWidth", &dpw, sizeof(dpw), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_preferredHeight", &dph, sizeof(dph), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_enableAutoSizing", &dauto, sizeof(dauto), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_fontSizeMin", &dfmin, sizeof(dfmin), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_fontSizeMax", &dfmax, sizeof(dfmax), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_enableWordWrapping", &dww, sizeof(dww), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_TextWrappingMode", &dtwm, sizeof(dtwm), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_overflowMode", &dovf, sizeof(dovf), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, to, "m_Maskable", &dmaskable, sizeof(dmaskable), &got);
                            }
                            proscenia_vm_class_t tcls = PROSCENIA_VM_HANDLE_NULL;
                            proscenia_vm_method_t m_rp = PROSCENIA_VM_HANDLE_NULL;
                            if (host->vtable->get_object_class && host->vtable->find_method &&
                                host->vtable->invoke_method &&
                                host->vtable->get_object_class(host, to, &tcls) ==
                                    PROSCENIA_SCRIPT_OK &&
                                host->vtable->find_method(host, tcls, "get_RevealProgress", 0u,
                                                          &m_rp) == PROSCENIA_SCRIPT_OK &&
                                m_rp) {
                                proscenia_value_t rpv{};
                                char eb[64] = {};
                                proscenia_error_buf_t ebuf{eb, sizeof(eb)};
                                if (host->vtable->invoke_method(host, m_rp, to, 0u, nullptr, &rpv,
                                                                &ebuf) == PROSCENIA_SCRIPT_OK &&
                                    rpv.kind == PROSCENIA_VAL_F32) {
                                    drp = rpv.as.f32;
                                }
                            }
                        }
                    }
                    info += " [Txt=\"" + bridge_.read_live_ui_text(host, *c) +
                            "\" tmp=" + (dt ? "1" : "0") + " mv=" + std::to_string(dmv) +
                            " rp=" + std::to_string(drp) + " fs=" + std::to_string(dfs) +
                            " auto=" + std::to_string(dauto) +
                            "(" + std::to_string(static_cast<int>(dfmin)) + "-" +
                            std::to_string(static_cast<int>(dfmax)) + ")" +
                            " ww=" + std::to_string(dww) + " twm=" + std::to_string(dtwm) +
                            " ovf=" + std::to_string(dovf) + " msk=" + std::to_string(dmaskable) +
                            " m=(" + std::to_string(static_cast<int>(dmargin.x)) + "," +
                            std::to_string(static_cast<int>(dmargin.y)) + "," +
                            std::to_string(static_cast<int>(dmargin.z)) + "," +
                            std::to_string(static_cast<int>(dmargin.w)) + ")" +
                            " pw=" + std::to_string(static_cast<int>(dpw)) +
                            " ph=" + std::to_string(static_cast<int>(dph)) +
                            " f=\"" + (df ? df->name_utf8 : "") + "\" c=(" +
                            std::to_string(dcol.r) + "," + std::to_string(dcol.g) + "," +
                            std::to_string(dcol.b) + "," + std::to_string(dcol.a) + ")]";
                }
            }
            std::printf("[GO-DUMP] %s\"%s\" r=(%.0f,%.0f,%.0f,%.0f) sd=(%.0f,%.0f) "
                        "ls=(%.2f,%.2f) ea=%.2f ca=%.2f cc=%.2f cull=%d%s\n",
                        indent.c_str(), go->name_utf8.c_str(), rect.x, rect.y, rect.width,
                        rect.height, tr->size_delta.x, tr->size_delta.y, tr->local_scale.x,
                        tr->local_scale.y, eff_alpha, cr_alpha, cr_color.a, cr_cull ? 1 : 0,
                        info.c_str());
        }

        const bool push_scissor = (has_mask || has_rect_mask_2d) && !dump_tree;
        bool push_poly_mask = false;
        if (push_scissor) {
            Rect mask_rect = rect;
            if (has_rect_mask_2d && rect_mask_2d_comp && host && host->vtable &&
                host->vtable->resolve_handle && host->vtable->get_field_bytes &&
                rect_mask_2d_comp->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t mobj = PROSCENIA_VM_HANDLE_NULL;
                Vec4 pad{0.0f, 0.0f, 0.0f, 0.0f}; // Unity RectMask2D.padding: (left, bottom, right, top)
                size_t psz = 0;
                if (host->vtable->resolve_handle(host, rect_mask_2d_comp->gc_handle, &mobj) ==
                        PROSCENIA_SCRIPT_OK &&
                    mobj != PROSCENIA_VM_HANDLE_NULL &&
                    host->vtable->get_field_bytes(host, mobj, "m_Padding", &pad, sizeof(pad),
                                                  &psz) == PROSCENIA_SCRIPT_OK &&
                    psz == sizeof(pad)) {
                    mask_rect.x += pad.x * eff_sx;
                    mask_rect.y += pad.w * eff_sy;
                    mask_rect.width =
                        std::max(0.0f, mask_rect.width - (pad.x + pad.z) * eff_sx);
                    mask_rect.height =
                        std::max(0.0f, mask_rect.height - (pad.y + pad.w) * eff_sy);
                }
            }
            const Rect clipped = intersect_rect(current_scissor(), mask_rect);
            if (clipped.width < 1.0f || clipped.height < 1.0f) return;
            if (!masks_only) {
                flush_ui_quads();
            }
            if (has_mask && ui_mask_stack.empty()) {
                const NativeAssetObject* mask_cr = nullptr;
                for (const auto* mc : go->components) {
                    if (mc && mc->class_id == 222) {
                        mask_cr = mc;
                        break;
                    }
                }
                if (mask_cr && mask_cr->cr_mesh_positions.size() >= 3u &&
                    mask_cr->cr_mesh_indices.size() >= 3u) {
                    const uint32_t mw = std::min(rt_w, config_.max_rt_dim);
                    const uint32_t mh = std::min(rt_h, config_.max_rt_dim);
                    auto build_mask_verts = [&]() -> std::vector<Vertex2D> {
                        const float piv_x =
                            rect.x + rect.width * (eff_flip_x ? (1.0f - tr->pivot.x) : tr->pivot.x);
                        const float piv_y =
                            rect.y + rect.height * (eff_flip_y ? tr->pivot.y : (1.0f - tr->pivot.y));
                        const float sx_to_rt = static_cast<float>(mw) / std::max(1.0f, vw);
                        const float sy_to_rt = static_cast<float>(mh) / std::max(1.0f, vh);
                        const float cs = std::cos(eff_rot);
                        const float sn = std::sin(eff_rot);
                        std::vector<Vertex2D> mv;
                        mv.reserve(mask_cr->cr_mesh_positions.size());
                        for (const auto& p : mask_cr->cr_mesh_positions) {
                            const float lx = p.x * eff_sx * (eff_flip_x ? -1.0f : 1.0f);
                            const float ly = -p.y * eff_sy * (eff_flip_y ? -1.0f : 1.0f);
                            const float rx =
                                (std::fabs(eff_rot) > 1e-4f) ? (lx * cs - ly * sn) : lx;
                            const float ry =
                                (std::fabs(eff_rot) > 1e-4f) ? (lx * sn + ly * cs) : ly;
                            mv.push_back(Vertex2D{(piv_x + rx) * sx_to_rt, (piv_y + ry) * sy_to_rt,
                                                  0.0f, 0.0f, Color{1.0f, 1.0f, 1.0f, 1.0f}});
                        }
                        return mv;
                    };
                    if (masks_only) {
                        collect_masks_only->push_back(
                            PreUiMaskRequest{go, build_mask_verts(), mask_cr->cr_mesh_indices});
                    } else if (pre_ui_masks) {
                        if (auto pit = pre_ui_masks->find(go);
                            pit != pre_ui_masks->end() && pit->second != kNullTextureHandle) {
                            ui_mask_stack.push_back(pit->second);
                            push_poly_mask = true;
                        }
                    } else if (allow_inline_mask_rt) {
                        if (ui_mask_rt_ == kNullTextureHandle || ui_mask_rt_w_ != mw ||
                            ui_mask_rt_h_ != mh) {
                            if (ui_mask_rt_ != kNullTextureHandle) {
                                backend.destroy_texture(ui_mask_rt_);
                                ui_mask_rt_ = kNullTextureHandle;
                            }
                            if (auto rtr = backend.create_render_target(mw, mh, true); rtr) {
                                ui_mask_rt_ = rtr.value();
                                ui_mask_rt_w_ = mw;
                                ui_mask_rt_h_ = mh;
                            }
                        }
                        if (ui_mask_rt_ != kNullTextureHandle &&
                            backend.begin_render_target(ui_mask_rt_, true,
                                                        Color{0.0f, 0.0f, 0.0f, 0.0f})) {
                            const std::vector<Vertex2D> mv = build_mask_verts();
                            Draw2DOptions mopts{};
                            backend.draw_indexed_triangles_ex(kNullTextureHandle, mv,
                                                              mask_cr->cr_mesh_indices, mopts);
                            backend.end_render_target();
                            ui_mask_stack.push_back(ui_mask_rt_);
                            push_poly_mask = true;
                        }
                    }
                }
            }
            if (!push_poly_mask && ui_mask_stack.empty() && !is_full_viewport(clipped)) {
                if (masks_only) {
                    const uint32_t mw = std::min(rt_w, config_.max_rt_dim);
                    const uint32_t mh = std::min(rt_h, config_.max_rt_dim);
                    const float sx_to_rt = static_cast<float>(mw) / std::max(1.0f, vw);
                    const float sy_to_rt = static_cast<float>(mh) / std::max(1.0f, vh);
                    const float x0 = clipped.x * sx_to_rt;
                    const float y0 = clipped.y * sy_to_rt;
                    const float x1 = (clipped.x + clipped.width) * sx_to_rt;
                    const float y1 = (clipped.y + clipped.height) * sy_to_rt;
                    const Color w{1.0f, 1.0f, 1.0f, 1.0f};
                    collect_masks_only->push_back(PreUiMaskRequest{
                        go,
                        {Vertex2D{x0, y0, 0, 0, w}, Vertex2D{x1, y0, 0, 0, w},
                         Vertex2D{x1, y1, 0, 0, w}, Vertex2D{x0, y1, 0, 0, w}},
                        {0u, 1u, 2u, 0u, 2u, 3u}});
                } else if (pre_ui_masks) {
                    if (auto pit = pre_ui_masks->find(go);
                        pit != pre_ui_masks->end() && pit->second != kNullTextureHandle) {
                        ui_mask_stack.push_back(pit->second);
                        push_poly_mask = true;
                    }
                }
            }
            scissor_stack.push_back(clipped);
            if (!masks_only) {
                apply_hw_scissor(&clipped);
            }
        }

        const bool next_inside_interactive = inside_interactive || go_has_button;
        const bool layer_visible =
            (cull_mask == ~0u) ||
            ((cull_mask & (1u << (static_cast<uint32_t>(go->layer) & 31u))) != 0u);
        if (!dump_tree && !masks_only) {
            const Rect hit_rect = intersect_rect(current_scissor(), rect);
            // Honor Unity GraphicRaycaster semantics: any enabled Graphic with raycastTarget
            // enabled participates in hit-testing regardless of alpha (transparent blockers and
            // button/slider/toggle child graphics). Ancestor bubbling in resolve_ui_click_target
            // promotes child hits to enclosing interactive controls and blocks otherwise.
            bool go_has_primary_ctrl = false;
            for (const auto* c : go->components) {
                if (c && c->enabled &&
                    (c->is_button || c->is_toggle || c->is_dropdown || c->is_slider)) {
                    go_has_primary_ctrl = true;
                    break;
                }
            }
            if (out_ui_hits && !cr_cull && eff_blocks && !go_has_primary_ctrl &&
                hit_rect.width > 1.0f && hit_rect.height > 1.0f) {
                const auto comps_snapshot = go->components;
                for (const auto* comp : comps_snapshot) {
                    if (!comp || !comp->enabled || !comp->ui_has_graphic ||
                        !is_graphic_raycast_target(*comp)) {
                        continue;
                    }
                    if (has_mask && !show_mask_graphic) continue;
                    out_ui_hits->push_back(UiHitEntry{nullptr, false, false, false, 0, hit_rect,
                                                      hit_rect, go->name_utf8, go, 0u});
                    break;
                }
            }

            const auto comps_snapshot = go->components;
            for (const auto* comp : comps_snapshot) {
                if (!comp || !comp->enabled) continue;
                if (out_ui_hits && comp->is_slider && eff_interact && eff_blocks) {
                    Rect track = rect;
                    Rect s_hit = rect;
                    if (const auto* handle_tr = bridge_.get_slider_handle_transform(host, *comp)) {
                        const auto* cont = handle_tr->parent;
                        if (cont && cont != tr) {
                            std::vector<const NativeAssetObject*> chain;
                            const auto* cur = cont;
                            for (int g = 0; cur && cur != tr && g < 8; ++g) {
                                chain.push_back(cur);
                                cur = cur->parent;
                            }
                            if (cur == tr) {
                                Rect cr = rect;
                                float csx = eff_sx, csy = eff_sy;
                                for (auto ci = chain.rbegin(); ci != chain.rend(); ++ci) {
                                    cr = compute_rect_transform_scaled(*ci, cr, csx, csy);
                                    csx *= std::fabs((*ci)->local_scale.x);
                                    csy *= std::fabs((*ci)->local_scale.y);
                                }
                                track = cr;
                                const Rect handle_r =
                                    compute_rect_transform_scaled(handle_tr, cr, csx, csy);
                                const float min_x = std::min({rect.x, track.x, handle_r.x});
                                const float min_y = std::min({rect.y, track.y, handle_r.y});
                                const float max_x = std::max(
                                    {rect.x + rect.width, track.x + track.width,
                                     handle_r.x + handle_r.width});
                                const float max_y = std::max(
                                    {rect.y + rect.height, track.y + track.height,
                                     handle_r.y + handle_r.height});
                                s_hit = Rect{min_x, min_y, max_x - min_x, max_y - min_y};
                            }
                        }
                    }
                    s_hit = intersect_rect(current_scissor(), s_hit);
                    if (s_hit.width > 1.0f && s_hit.height > 1.0f) {
                        const int32_t sdir = bridge_.get_slider_direction(host, *comp);
                        out_ui_hits->push_back(UiHitEntry{comp, false, true, false, sdir, s_hit,
                                                          track, go->name_utf8, go, 0u});
                        ++stats.ui_buttons;
                    }
                } else if (out_ui_hits &&
                           (comp->is_button || comp->is_toggle || comp->is_dropdown) &&
                           eff_interact && eff_blocks && hit_rect.width > 1.0f &&
                           hit_rect.height > 1.0f) {
                    out_ui_hits->push_back(UiHitEntry{comp, false, false, false, 0, hit_rect,
                                                      hit_rect, go->name_utf8, go, 0u});
                    ++stats.ui_buttons;
                } else if (out_ui_hits && comp->is_scroll_rect && eff_interact && eff_blocks &&
                           hit_rect.width > 1.0f && hit_rect.height > 1.0f) {
                    out_ui_hits->push_back(UiHitEntry{comp, false, false, true, 0, hit_rect,
                                                      hit_rect, go->name_utf8, go, 0u});
                }
                // Components such as UnityEngine.EventSystems.EventTrigger implement both
                // IScrollHandler and IPointer*Handler, so emit pointer hits independently of
                // is_scroll_rect instead of shadowing them.
                if (out_ui_hits && comp->is_pointer_handler && eff_interact && eff_blocks &&
                    hit_rect.width > 1.0f && hit_rect.height > 1.0f) {
                    if (go_has_canvas && !has_raycast_graphic_for_handler(go, 0) && tr) {
                        // A root Canvas GO (e.g. Naninovel.UI.ContinueInputUI) may host an
                        // IPointerDown/Click handler whose transparent raycast Graphic lives on a
                        // child (Wrapper/Trigger). Check immediate non-Canvas children too.
                        bool child_has_rt = false;
                        for (const auto* ch : tr->children) {
                            if (ch && ch->owner_go && ch->class_id == 224 &&
                                has_raycast_graphic_for_handler(ch->owner_go, 1)) {
                                child_has_rt = true;
                                break;
                            }
                        }
                        if (child_has_rt) {
                            const auto ins =
                                out_ui_hits->begin() +
                                static_cast<std::ptrdiff_t>(
                                    std::min(canvas_hits_start, out_ui_hits->size()));
                            out_ui_hits->insert(
                                ins, UiHitEntry{comp, true, false, false, 0, hit_rect, hit_rect,
                                                go->name_utf8, go, comp->pointer_handler_mask});
                        }
                    } else {
                        insert_ui_pointer_hit(*out_ui_hits, canvas_hits_start, comp, go_has_canvas,
                                              hit_rect, go->name_utf8);
                    }
                }

                if (layer_visible && eff_alpha > 0.01f && !cr_cull && cr_alpha > 0.01f &&
                    comp->ui_has_graphic && !(has_mask && !show_mask_graphic)) {
                    Color live_col = bridge_.read_live_ui_color(host, *comp, false, false);
                    const NativeAssetObject* raw_live_tex = nullptr;
                    if (comp->ui_is_raw_image) {
                        raw_live_tex = bridge_.read_live_ui_texture(host, *comp);
                        if (raw_live_tex && raw_live_tex->class_id == 84 && host && host->vtable &&
                            host->vtable->resolve_handle && host->vtable->get_field_ptr) {
                            proscenia_vm_object_t ro = PROSCENIA_VM_HANDLE_NULL;
                            void* mp = nullptr;
                            if (host->vtable->resolve_handle(host, comp->gc_handle, &ro) ==
                                    PROSCENIA_SCRIPT_OK &&
                                ro &&
                                host->vtable->get_field_ptr(host, ro, "m_Material", &mp) ==
                                    PROSCENIA_SCRIPT_OK &&
                                mp) {
                                live_col.r = 1.0f;
                                live_col.g = 1.0f;
                                live_col.b = 1.0f;
                            }
                        }
                    }
                    const Color draw_col{
                        std::clamp(live_col.r * cr_color.r, 0.0f, 1.0f),
                        std::clamp(live_col.g * cr_color.g, 0.0f, 1.0f),
                        std::clamp(live_col.b * cr_color.b, 0.0f, 1.0f),
                        std::clamp(live_col.a * cr_color.a, 0.0f, 1.0f) * cr_alpha,
                    };
                    if (draw_col.a <= 0.01f) continue;
                    TextureHandle th = kNullTextureHandle;
                    Rect uv{0.0f, 0.0f, 1.0f, 1.0f};
                    Rect draw_rect = rect;
                    const NativeAssetObject* sp = nullptr;
                    uint32_t tex_w = 0, tex_h = 0;
                    if (!comp->ui_is_raw_image) {
                        const auto* live_sp = bridge_.read_live_ui_sprite(host, *comp);
                        if (live_sp && live_sp->class_id == 213) {
                            sp = live_sp;
                            const auto* te =
                                ensure_gpu_texture_obj(backend, sp->sprite_texture, -1, frame_idx);
                            if (!te) {
                                te = ensure_gpu_texture(backend, sp->sprite_tex_file_key,
                                                        sp->sprite_tex_path_id, -1, frame_idx);
                            }
                            if (te) {
                                th = te->handle;
                                tex_w = te->width;
                                tex_h = te->height;
                                uv = sprite_rect_to_top_down_uv(sp->sprite_rect, te->width,
                                                                te->height);
                            }
                        }
                    } else {
                        const auto* live_tex =
                            raw_live_tex ? raw_live_tex : bridge_.read_live_ui_texture(host, *comp);
                        if (live_tex && (live_tex->class_id == 28 || live_tex->class_id == 84)) {
                            const auto* te =
                                ensure_gpu_texture_obj(backend, live_tex, -1, frame_idx);
                            if (te) {
                                th = te->handle;
                                tex_w = te->width;
                                tex_h = te->height;
                                uv = bridge_.read_live_ui_uv_rect(host, *comp);
                                if (live_tex->class_id == 84 && config_.flip_rt_v &&
                                    cam_rt_gpu_.contains(live_tex)) {
                                    uv.y = uv.y + uv.height;
                                    uv.height = -uv.height;
                                }
                            }
                        }
                    }
                    if (th != kNullTextureHandle) {
                        Vec2 st_scale{1.0f, 1.0f};
                        Vec2 st_offset{0.0f, 0.0f};
                        if (bridge_.read_live_ui_material_st(host, *comp, st_scale, st_offset)) {
                            const float v_bu_min = 1.0f - (uv.y + uv.height) + uv.height * st_offset.y;
                            const float new_h = uv.height * st_scale.y;
                            uv.x = uv.x + uv.width * st_offset.x;
                            uv.width = uv.width * st_scale.x;
                            uv.y = 1.0f - (v_bu_min + new_h);
                            uv.height = new_h;
                        }
                    }
                    if (draw_rect.width > 0.5f && draw_rect.height > 0.5f) {
                        const SpriteTrimPadding* trim_pad =
                            (th != kNullTextureHandle && !comp->ui_is_raw_image && sp)
                                ? lookup_sprite_trim_padding(sp)
                                : nullptr;
                        if (th != kNullTextureHandle && comp->ui_preserve_aspect && sp &&
                            sp->sprite_rect.width > 0.5f && sp->sprite_rect.height > 0.5f) {
                            const float sw_ref = trim_pad ? trim_pad->orig_w : sp->sprite_rect.width;
                            const float sh_ref = trim_pad ? trim_pad->orig_h : sp->sprite_rect.height;
                            const float sa = sw_ref / sh_ref;
                            const float da = draw_rect.width / draw_rect.height;
                            if (sa > da) {
                                const float nh = draw_rect.width / sa;
                                draw_rect.y += (draw_rect.height - nh) * 0.5f;
                                draw_rect.height = nh;
                            } else {
                                const float nw = draw_rect.height * sa;
                                draw_rect.x += (draw_rect.width - nw) * 0.5f;
                                draw_rect.width = nw;
                            }
                        }
                        if (trim_pad && comp->ui_image_type != 1) {
                            // Apply Unity SpriteAtlas tight-trimming padding inset so trimmed
                            // sprites (e.g. AutoToggle_Off 217x109 inside 253x169) keep exact
                            // untrimmed visual size and position instead of stretching to fill rect.
                            const float ow = draw_rect.width;
                            const float oh = draw_rect.height;
                            const float nw = trim_pad->w_frac * ow;
                            const float nh = trim_pad->h_frac * oh;
                            float dcx =
                                (trim_pad->left_frac + trim_pad->w_frac * 0.5f - 0.5f) * ow;
                            float dcy =
                                (trim_pad->top_frac + trim_pad->h_frac * 0.5f - 0.5f) * oh;
                            if (eff_flip_x) dcx = -dcx;
                            if (eff_flip_y) dcy = -dcy;
                            const float ocx = draw_rect.x + ow * 0.5f;
                            const float ocy = draw_rect.y + oh * 0.5f;
                            float rcx = ocx + dcx;
                            float rcy = ocy + dcy;
                            if (std::fabs(eff_rot) > 1e-4f) {
                                const float cs = std::cos(eff_rot);
                                const float sn = std::sin(eff_rot);
                                rcx = ocx + dcx * cs - dcy * sn;
                                rcy = ocy + dcx * sn + dcy * cs;
                            }
                            draw_rect = Rect{rcx - nw * 0.5f, rcy - nh * 0.5f, nw, nh};
                        }
                        if (diag.diag_ui && (frame_idx == 25 || diag.dump_diag_go)) {
                            std::string root_nm =
                                (go->transform && go->transform->parent &&
                                 go->transform->parent->owner_go)
                                    ? go->transform->parent->owner_go->name_utf8
                                    : "";
                            std::printf("[UI-DRAW] go=\"%s\" p=\"%s\" rect=(%.0f,%.0f,%.0f,%.0f) "
                                        "type=%d tex=%llu col=(%.2f,%.2f,%.2f) alpha=%.2f "
                                        "cr_a=%.2f cr_ca=%.2f\n",
                                        go->name_utf8.c_str(), root_nm.c_str(), draw_rect.x,
                                        draw_rect.y, draw_rect.width, draw_rect.height,
                                        comp->ui_image_type, static_cast<unsigned long long>(th),
                                        draw_col.r, draw_col.g, draw_col.b,
                                        eff_alpha * draw_col.a, cr_alpha, cr_color.a);
                        }
                        const bool graphic_maskable = is_graphic_maskable(*comp);
                        const bool unmasked_graphic = !scissor_stack.empty() && !graphic_maskable;
                        const TextureHandle active_mask_tex =
                            (graphic_maskable && !ui_mask_stack.empty()) ? ui_mask_stack.back()
                                                                         : kNullTextureHandle;
                        if (unmasked_graphic) {
                            flush_ui_quads();
                            apply_hw_scissor(nullptr);
                        }
                        const size_t q_start = ui_quads.size();
                        if (th != kNullTextureHandle && !comp->ui_is_raw_image &&
                            comp->ui_image_type == 1 && sp) {
                            const size_t before = ui_quads.size();
                            append_nine_slice_quads(ui_quads, th, draw_rect, sp->sprite_rect,
                                                    sp->sprite_border, tex_w, tex_h, ui_scale,
                                                    draw_col, eff_alpha, eff_rot, eff_flip_x,
                                                    eff_flip_y);
                            if (ui_quads.size() > before + 1u) ++stats.ui_nine_slices;
                        } else {
                            bool skip_fill = false;
                            if (!comp->ui_is_raw_image && comp->ui_image_type == 3) {
                                float fill_amt = comp->ui_fill_amount;
                                int32_t fill_method = comp->ui_fill_method;
                                int32_t fill_origin = comp->ui_fill_origin;
                                if (host && host->vtable && host->vtable->resolve_handle &&
                                    host->vtable->get_field_bytes &&
                                    comp->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                                    proscenia_vm_object_t io = PROSCENIA_VM_HANDLE_NULL;
                                    if (host->vtable->resolve_handle(host, comp->gc_handle, &io) ==
                                            PROSCENIA_SCRIPT_OK &&
                                        io != PROSCENIA_VM_HANDLE_NULL) {
                                        size_t got = 0u;
                                        float live_fa = fill_amt;
                                        if (host->vtable->get_field_bytes(
                                                host, io, "m_FillAmount", &live_fa, sizeof(live_fa),
                                                &got) == PROSCENIA_SCRIPT_OK &&
                                            got == sizeof(live_fa) && std::isfinite(live_fa)) {
                                            fill_amt = live_fa;
                                        }
                                        int32_t live_fm = fill_method;
                                        if (host->vtable->get_field_bytes(
                                                host, io, "m_FillMethod", &live_fm, sizeof(live_fm),
                                                &got) == PROSCENIA_SCRIPT_OK &&
                                            got == sizeof(live_fm)) {
                                            fill_method = live_fm;
                                        }
                                        int32_t live_fo = fill_origin;
                                        if (host->vtable->get_field_bytes(
                                                host, io, "m_FillOrigin", &live_fo, sizeof(live_fo),
                                                &got) == PROSCENIA_SCRIPT_OK &&
                                            got == sizeof(live_fo)) {
                                            fill_origin = live_fo;
                                        }
                                    }
                                }
                                const float f = std::clamp(fill_amt, 0.0f, 1.0f);
                                if (f <= 0.001f) {
                                    skip_fill = true;
                                } else if (f < 0.999f) {
                                    if (fill_method == 1) {
                                        // Image.FillMethod.Vertical: origin 0=Bottom, 1=Top
                                        const float cut = 1.0f - f;
                                        if (fill_origin == 0) {
                                            uv.y += uv.height * cut;
                                        }
                                        if ((fill_origin == 0) != eff_flip_y) {
                                            draw_rect.y += draw_rect.height * cut;
                                        }
                                        draw_rect.height *= f;
                                        uv.height *= f;
                                    } else {
                                        // Image.FillMethod.Horizontal (0=Left, 1=Right) + fallback
                                        const float cut = 1.0f - f;
                                        const bool from_right = (fill_method == 0 && fill_origin == 1);
                                        if (from_right) {
                                            uv.x += uv.width * cut;
                                        }
                                        if (from_right != eff_flip_x) {
                                            draw_rect.x += draw_rect.width * cut;
                                        }
                                        draw_rect.width *= f;
                                        uv.width *= f;
                                    }
                                }
                            }
                            if (!skip_fill) {
                                uv = apply_ui_uv_flip(uv, eff_flip_x, eff_flip_y);
                                ui_quads.push_back(
                                    UiQuadItem{th, draw_rect, uv, draw_col, eff_alpha, eff_rot});
                            }
                        }
                        if (active_mask_tex != kNullTextureHandle) {
                            for (size_t qi = q_start; qi < ui_quads.size(); ++qi) {
                                ui_quads[qi].mask_texture = active_mask_tex;
                            }
                        }
                        if (unmasked_graphic) {
                            flush_ui_quads();
                            apply_hw_scissor(&scissor_stack.back());
                        }
                    }
                }
                if (layer_visible && eff_alpha > 0.01f && !cr_cull && cr_alpha > 0.01f &&
                    comp->ui_has_text) {
                    const bool is_tmp = is_tmp_text_component(*comp);
                    const bool allow_overflow_h =
                        is_tmp ? (comp->ui_text_overflow_h == 0 && !comp->ui_text_wrap)
                               : (comp->ui_text_overflow_h == 1);
                    const bool allow_overflow_v =
                        is_tmp ? (comp->ui_text_overflow_h == 0)
                               : (comp->ui_text_overflow_v == 1);
                    if ((!allow_overflow_h && rect.width < 8.0f) ||
                        (!allow_overflow_v && rect.height < 8.0f)) {
                        continue;
                    }
                    const Color live_txt_col =
                        bridge_.read_live_ui_color(host, *comp, true, is_tmp);
                    const Color draw_txt_col{
                        live_txt_col.r * cr_color.r,
                        live_txt_col.g * cr_color.g,
                        live_txt_col.b * cr_color.b,
                        live_txt_col.a * cr_color.a * cr_alpha,
                    };
                    if (draw_txt_col.a <= 0.01f) continue;
                    const std::string live = bridge_.read_live_ui_text(host, *comp);
                    if (!live.empty()) {
                        Rect text_rect = rect;
                        if (is_tmp && host && host->vtable && host->vtable->resolve_handle &&
                            host->vtable->get_field_bytes &&
                            comp->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                            proscenia_vm_object_t tobj = PROSCENIA_VM_HANDLE_NULL;
                            Vec4 margin{0.0f, 0.0f, 0.0f, 0.0f};
                            size_t msz = 0;
                            if (host->vtable->resolve_handle(host, comp->gc_handle, &tobj) ==
                                    PROSCENIA_SCRIPT_OK &&
                                tobj != PROSCENIA_VM_HANDLE_NULL &&
                                host->vtable->get_field_bytes(host, tobj, "m_margin", &margin,
                                                              sizeof(margin), &msz) ==
                                    PROSCENIA_SCRIPT_OK &&
                                msz == sizeof(margin)) {
                                // Public TMPro.TMP_Text.margin = Vector4(left, top, right, bottom).
                                text_rect.x += margin.x * eff_sx;
                                text_rect.y += margin.y * eff_sy;
                                text_rect.width =
                                    std::max(0.0f, text_rect.width - (margin.x + margin.z) * eff_sx);
                                text_rect.height =
                                    std::max(0.0f, text_rect.height - (margin.y + margin.w) * eff_sy);
                            }
                        }
                        const float live_fs = bridge_.read_live_ui_font_size(host, *comp);
                        const int32_t live_al = bridge_.read_live_ui_alignment(host, *comp);
                        const float text_scale = (eff_sy > 1e-3f) ? eff_sy : ui_scale;
                        const float raw_px = live_fs * text_scale;
                        const float max_px = std::max(160.0f, 160.0f * text_scale);
                        float px =
                            allow_overflow_v
                                ? std::clamp(raw_px, 10.0f, max_px)
                                : std::clamp(raw_px, 10.0f, std::max(14.0f, text_rect.height * 0.85f));
                        const auto* font_nat = bridge_.read_live_ui_font(host, *comp);
                        // Honor TMPro.TMP_Text.enableAutoSizing (m_enableAutoSizing, m_fontSizeMin,
                        // m_fontSizeMax) so narrow UI labels shrink cleanly to fit without clipping.
                        if (is_tmp && host && host->vtable && host->vtable->resolve_handle &&
                            host->vtable->get_field_bytes &&
                            comp->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                            text_rect.width >= 8.0f && text_rect.height >= 8.0f) {
                            proscenia_vm_object_t tobj = PROSCENIA_VM_HANDLE_NULL;
                            uint8_t auto_sz = 0;
                            size_t asz = 0;
                            if (host->vtable->resolve_handle(host, comp->gc_handle, &tobj) ==
                                    PROSCENIA_SCRIPT_OK &&
                                tobj != PROSCENIA_VM_HANDLE_NULL &&
                                host->vtable->get_field_bytes(host, tobj, "m_enableAutoSizing",
                                                              &auto_sz, sizeof(auto_sz), &asz) ==
                                    PROSCENIA_SCRIPT_OK &&
                                asz == sizeof(auto_sz) && auto_sz != 0u) {
                                float fs_min = 10.0f;
                                float fs_max = live_fs;
                                uint8_t ww = comp->ui_text_wrap ? 1u : 0u;
                                size_t got = 0;
                                (void)host->vtable->get_field_bytes(host, tobj, "m_fontSizeMin",
                                                                    &fs_min, sizeof(fs_min), &got);
                                (void)host->vtable->get_field_bytes(host, tobj, "m_fontSizeMax",
                                                                    &fs_max, sizeof(fs_max), &got);
                                (void)host->vtable->get_field_bytes(
                                    host, tobj, "m_enableWordWrapping", &ww, sizeof(ww), &got);
                                const float min_px = std::clamp(
                                    (fs_min > 0.0f ? fs_min : 10.0f) * text_scale, 8.0f, max_px);
                                const float hi_init = std::clamp(
                                    (fs_max > 0.0f ? fs_max : live_fs) * text_scale, min_px,
                                    max_px);
                                const float measure_w = (ww != 0u) ? text_rect.width : 1e6f;
                                const Vec2 m_hi = measure_text(live, hi_init, measure_w, font_nat);
                                if (m_hi.x <= text_rect.width * 0.98f &&
                                    m_hi.y <= text_rect.height * 0.98f) {
                                    px = hi_init;
                                } else {
                                    float lo = min_px;
                                    float hi = hi_init;
                                    for (int bi = 0; bi < 6; ++bi) {
                                        const float mid = 0.5f * (lo + hi);
                                        const Vec2 m = measure_text(live, mid, measure_w, font_nat);
                                        if (m.x <= text_rect.width * 0.98f &&
                                            m.y <= text_rect.height * 0.98f) {
                                            lo = mid;
                                        } else {
                                            hi = mid;
                                        }
                                    }
                                    px = lo;
                                }
                            }
                        }
                        const float box_w =
                            allow_overflow_h ? std::max(text_rect.width, vw) : text_rect.width;
                        const float box_h =
                            allow_overflow_v ? std::max(text_rect.height, px * 2.5f) : text_rect.height;
                        const float max_tex_w =
                            std::clamp(std::max(2048.0f, vw), 2048.0f,
                                       static_cast<float>(std::max<uint32_t>(2048u, config_.max_rt_dim)));
                        const float max_tex_h =
                            std::clamp(std::max(1024.0f, vh), 1024.0f,
                                       static_cast<float>(std::max<uint32_t>(1024u, config_.max_rt_dim)));
                        const UiTextAlign align = map_text_alignment_full(live_al, is_tmp);
                        bool baked_rgb = false;
                        Color uniform_rgb{-1.0f, -1.0f, -1.0f, 1.0f};
                        if (const auto* te = get_or_create_text_tex(
                                backend, live, px,
                                static_cast<uint32_t>(std::clamp(box_w, 32.0f, max_tex_w)),
                                static_cast<uint32_t>(std::clamp(box_h, 24.0f, max_tex_h)),
                                align.horiz, font_nat, &live_txt_col, &baked_rgb, &uniform_rgb,
                                live_fs)) {
                            Color main_txt_col = draw_txt_col;
                            if (baked_rgb) {
                                main_txt_col.r = cr_color.r;
                                main_txt_col.g = cr_color.g;
                                main_txt_col.b = cr_color.b;
                            } else if (uniform_rgb.r >= 0.0f) {
                                main_txt_col.r = uniform_rgb.r * cr_color.r;
                                main_txt_col.g = uniform_rgb.g * cr_color.g;
                                main_txt_col.b = uniform_rgb.b * cr_color.b;
                            }
                            float tw = static_cast<float>(te->width);
                            float th = static_cast<float>(te->height);
                            float fit_s = 1.0f;
                            if (!allow_overflow_h && text_rect.width >= 1.0f && tw > text_rect.width) {
                                fit_s = std::min(fit_s, text_rect.width / std::max(1.0f, tw));
                            }
                            if (!allow_overflow_v && text_rect.height >= 1.0f && th > text_rect.height) {
                                fit_s = std::min(fit_s, text_rect.height / std::max(1.0f, th));
                            }
                            tw *= fit_s;
                            th *= fit_s;
                            float tx = text_rect.x + (text_rect.width - tw) * 0.5f;
                            if (align.horiz == 0) tx = text_rect.x;
                            else if (align.horiz == 2) tx = text_rect.x + text_rect.width - tw;
                            float ty = text_rect.y + (text_rect.height - th) * 0.5f;
                            if (align.vert == 0) ty = text_rect.y;
                            else if (align.vert == 2) ty = text_rect.y + text_rect.height - th;
                            if (diag.diag_ui && (frame_idx == 35 || diag.dump_diag_go)) {
                                std::printf("[TXT-DRAW] go=\"%s\" text=\"%s\" raw_al=%d tmp=%d "
                                            "px=%.1f te=(%u,%u) box=(%.0f,%.0f) "
                                            "r=(%.0f,%.0f,%.0f,%.0f) col=(%.2f,%.2f,%.2f,%.2f) "
                                            "l=(%.2f,%.2f,%.2f) cr=(%.2f,%.2f,%.2f) al=(%d,%d) "
                                            "a=%.2f f=\"%s\"\n",
                                            go->name_utf8.c_str(), live.c_str(), live_al,
                                            is_tmp ? 1 : 0, px, te->width, te->height, rect.width,
                                            rect.height, tx, ty, tw, th, draw_txt_col.r,
                                            draw_txt_col.g, draw_txt_col.b, draw_txt_col.a,
                                            live_txt_col.r, live_txt_col.g, live_txt_col.b,
                                            cr_color.r, cr_color.g, cr_color.b, align.horiz,
                                            align.vert, eff_alpha,
                                            font_nat ? font_nat->name_utf8.c_str() : "");
                            }
                            const bool unmasked_text =
                                !scissor_stack.empty() && !is_graphic_maskable(*comp);
                            if (unmasked_text) {
                                flush_ui_quads();
                                apply_hw_scissor(nullptr);
                            }
                            const Rect text_uv = apply_ui_uv_flip(
                                Rect{0.0f, 0.0f, 1.0f, 1.0f}, eff_flip_x, eff_flip_y);
                            bool drew_ui_shadow = false;
                            for (const auto* fx : go->components) {
                                if (!fx || !fx->enabled || !fx->ui_has_shadow) continue;
                                const float sdx = fx->ui_effect_distance.x * ui_scale;
                                const float sdy = -fx->ui_effect_distance.y * ui_scale;
                                Color scol = fx->ui_effect_color;
                                scol.a *= fx->ui_use_graphic_alpha ? draw_txt_col.a
                                                                   : (cr_color.a * cr_alpha);
                                if (scol.a <= 0.01f) continue;
                                drew_ui_shadow = true;
                                if (fx->ui_is_outline) {
                                    const float ox[4]{sdx, sdx, -sdx, -sdx};
                                    const float oy[4]{sdy, -sdy, sdy, -sdy};
                                    for (int oi = 0; oi < 4; ++oi) {
                                        ui_quads.push_back(UiQuadItem{
                                            te->handle, Rect{tx + ox[oi], ty + oy[oi], tw, th},
                                            text_uv, scol, eff_alpha, eff_rot});
                                    }
                                } else {
                                    ui_quads.push_back(UiQuadItem{
                                        te->handle, Rect{tx + sdx, ty + sdy, tw, th},
                                        text_uv, scol, eff_alpha, eff_rot});
                                }
                            }
                            // TMP SDF material presets (e.g. "*@Outline_Shadow", "*@Shadow*")
                            // bake outline/underlay in shader; emulate with subtle dark shadow/outline.
                            if (!drew_ui_shadow && is_tmp && host && host->vtable &&
                                host->vtable->resolve_handle && host->vtable->get_field_ptr &&
                                comp->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                                proscenia_vm_object_t tobj = PROSCENIA_VM_HANDLE_NULL;
                                if (host->vtable->resolve_handle(host, comp->gc_handle, &tobj) ==
                                        PROSCENIA_SCRIPT_OK &&
                                    tobj != PROSCENIA_VM_HANDLE_NULL) {
                                    const NativeAssetObject* mat_nat = nullptr;
                                    for (const char* mfield :
                                         {"m_sharedMaterial", "m_fontMaterial", "m_Material"}) {
                                        void* mobj_raw = nullptr;
                                        if (host->vtable->get_field_ptr(host, tobj, mfield,
                                                                        &mobj_raw) ==
                                                PROSCENIA_SCRIPT_OK &&
                                            mobj_raw) {
                                            if (const auto* mn = bridge_.find_native(mobj_raw)) {
                                                mat_nat = mn;
                                                break;
                                            }
                                            void* cptr = nullptr;
                                            if (host->vtable->get_field_ptr(
                                                    host,
                                                    reinterpret_cast<proscenia_vm_object_t>(
                                                        mobj_raw),
                                                    "m_CachedPtr", &cptr) == PROSCENIA_SCRIPT_OK &&
                                                cptr) {
                                                mat_nat = bridge_.find_native(cptr);
                                                if (mat_nat) break;
                                            }
                                        }
                                    }
                                    if (mat_nat && !mat_nat->name_utf8.empty()) {
                                        const std::string mlow = to_lower_ascii(mat_nat->name_utf8);
                                        const float mat_ow =
                                            bridge_.get_material_float(mat_nat, "_OutlineWidth")
                                                .value_or(0.0f);
                                        const bool has_outline =
                                            (mat_ow > 0.01f) ||
                                            (mlow.find("outline") != std::string::npos);
                                        const bool has_shadow =
                                            mlow.find("shadow") != std::string::npos;
                                        if (has_shadow) {
                                            const float uox =
                                                bridge_.get_material_float(mat_nat, "_UnderlayOffsetX")
                                                    .value_or(0.0f);
                                            const float uoy =
                                                bridge_.get_material_float(mat_nat, "_UnderlayOffsetY")
                                                    .value_or(0.0f);
                                            const float sdx =
                                                (std::fabs(uox) > 1e-3f)
                                                    ? std::clamp(px * uox * 0.07f, -8.0f * ui_scale,
                                                                 8.0f * ui_scale)
                                                    : std::clamp(px * 0.055f, 1.5f * ui_scale,
                                                                 6.0f * ui_scale);
                                            const float sdy =
                                                (std::fabs(uoy) > 1e-3f)
                                                    ? std::clamp(px * (-uoy) * 0.07f,
                                                                 -8.0f * ui_scale, 8.0f * ui_scale)
                                                    : std::clamp(px * 0.065f, 2.0f * ui_scale,
                                                                 7.0f * ui_scale);
                                            const Color raw_uc =
                                                bridge_.get_material_color(mat_nat, "_UnderlayColor")
                                                    .value_or(Color{0.0f, 0.0f, 0.0f, 0.72f});
                                            const Color scol{
                                                raw_uc.r, raw_uc.g, raw_uc.b,
                                                std::max(0.65f, raw_uc.a) * draw_txt_col.a};
                                            ui_quads.push_back(UiQuadItem{
                                                te->handle, Rect{tx + sdx, ty + sdy, tw, th},
                                                text_uv, scol, eff_alpha, eff_rot});
                                        }
                                        if (has_outline) {
                                            const float eff_ow =
                                                (mat_ow > 0.01f) ? mat_ow : 0.24f;
                                            const float d = std::clamp(
                                                px * eff_ow * 0.22f, 1.8f * ui_scale,
                                                8.0f * ui_scale);
                                            const Color raw_oc =
                                                bridge_.get_material_color(mat_nat, "_OutlineColor")
                                                    .value_or(Color{0.0f, 0.0f, 0.0f, 0.96f});
                                            const Color ocol{
                                                raw_oc.r, raw_oc.g, raw_oc.b,
                                                std::max(0.88f, raw_oc.a) * draw_txt_col.a};
                                            // For thicker outlines (>=2.2px), draw an inner fill
                                            // ring plus a 12-tap outer ring so serif hairlines
                                            // keep a solid, gap-free SDF-like border.
                                            if (d >= 2.2f) {
                                                const float d_in = d * 0.52f;
                                                const float di = d_in * 0.7071f;
                                                const float iox[8]{d_in, -d_in, 0.0f, 0.0f,
                                                                   di,   di,    -di,  -di};
                                                const float ioy[8]{0.0f, 0.0f, d_in, -d_in,
                                                                   di,   -di,  di,   -di};
                                                for (int oi = 0; oi < 8; ++oi) {
                                                    ui_quads.push_back(UiQuadItem{
                                                        te->handle,
                                                        Rect{tx + iox[oi], ty + ioy[oi], tw, th},
                                                        text_uv, ocol, eff_alpha, eff_rot});
                                                }
                                                constexpr float kCos30 = 0.8660254f;
                                                constexpr float kSin30 = 0.5f;
                                                const float c30 = d * kCos30;
                                                const float s30 = d * kSin30;
                                                const float ox[12]{d,    c30,  s30,  0.0f,
                                                                   -s30, -c30, -d,   -c30,
                                                                   -s30, 0.0f, s30,  c30};
                                                const float oy[12]{0.0f, s30,  c30,  d,
                                                                   c30,  s30,  0.0f, -s30,
                                                                   -c30, -d,   -c30, -s30};
                                                for (int oi = 0; oi < 12; ++oi) {
                                                    ui_quads.push_back(UiQuadItem{
                                                        te->handle,
                                                        Rect{tx + ox[oi], ty + oy[oi], tw, th},
                                                        text_uv, ocol, eff_alpha, eff_rot});
                                                }
                                            } else {
                                                const float diag = d * 0.7071f;
                                                const float ox[8]{d,    -d,   0.0f, 0.0f,
                                                                  diag, diag, -diag, -diag};
                                                const float oy[8]{0.0f, 0.0f, d,    -d,
                                                                  diag, -diag, diag, -diag};
                                                for (int oi = 0; oi < 8; ++oi) {
                                                    ui_quads.push_back(UiQuadItem{
                                                        te->handle,
                                                        Rect{tx + ox[oi], ty + oy[oi], tw, th},
                                                        text_uv, ocol, eff_alpha, eff_rot});
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            ui_quads.push_back(UiQuadItem{te->handle, Rect{tx, ty, tw, th},
                                                          text_uv, main_txt_col, eff_alpha,
                                                          eff_rot});
                            ++stats.ui_texts;
                            if (unmasked_text) {
                                flush_ui_quads();
                                apply_hw_scissor(&scissor_stack.back());
                            }
                        }
                    }
                }
            }
        }

        const auto children_snapshot = tr->children;
        if (active_layout) {
            std::vector<Vec2> child_sizes;
            std::vector<Vec2> child_flex;
            for (const auto* ch_tr : children_snapshot) {
                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                    ch_tr->class_id != 224) {
                    continue;
                }
                const auto le = get_game_object_layout_element(ch_tr->owner_go);
                if (le.ignore_layout) {
                    continue;
                }
                const Rect nat_r = compute_rect_transform_scaled(ch_tr, rect, ui_scale, ui_scale);
                const Vec2 pref =
                    measure_preferred(measure_preferred, ch_tr->owner_go, rect, depth + 1);
                const float cw =
                    (active_layout->control_width || nat_r.width < 1.0f) ? pref.x : nat_r.width;
                const float ch =
                    (active_layout->control_height || nat_r.height < 1.0f) ? pref.y : nat_r.height;
                child_sizes.push_back(Vec2{std::max(0.0f, cw), std::max(0.0f, ch)});
                child_flex.push_back(
                    Vec2{std::max(0.0f, le.flexible_width), std::max(0.0f, le.flexible_height)});
            }
            LayoutGroupSpec scaled_spec = *active_layout;
            scaled_spec.padding_left *= ui_scale;
            scaled_spec.padding_right *= ui_scale;
            scaled_spec.padding_top *= ui_scale;
            scaled_spec.padding_bottom *= ui_scale;
            scaled_spec.spacing *= ui_scale;
            scaled_spec.cell_size.x *= ui_scale;
            scaled_spec.cell_size.y *= ui_scale;
            scaled_spec.grid_spacing.x *= ui_scale;
            scaled_spec.grid_spacing.y *= ui_scale;
            const auto solved =
                solve_layout_group_children(rect, scaled_spec, child_sizes, child_flex);
            size_t layout_i = 0u;
            for (const auto* ch_tr : children_snapshot) {
                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                    ch_tr->class_id != 224) {
                    continue;
                }
                const auto le = get_game_object_layout_element(ch_tr->owner_go);
                if (le.ignore_layout) {
                    fn(fn, ch_tr->owner_go, rect, eff_alpha, eff_interact, eff_blocks, nullptr,
                       eff_rot, depth + 1, dump_tree, next_inside_interactive, false, eff_sx,
                       eff_sy, eff_flip_x, eff_flip_y);
                } else if (layout_i < solved.size()) {
                    fn(fn, ch_tr->owner_go, rect, eff_alpha, eff_interact, eff_blocks,
                       &solved[layout_i++], eff_rot, depth + 1, dump_tree, next_inside_interactive,
                       false, eff_sx, eff_sy, eff_flip_x, eff_flip_y);
                }
            }
        } else {
            for (const auto* ch_tr : children_snapshot) {
                if (ch_tr && ch_tr->owner_go) {
                    fn(fn, ch_tr->owner_go, rect, eff_alpha, eff_interact, eff_blocks, nullptr,
                       eff_rot, depth + 1, dump_tree, next_inside_interactive, false, eff_sx,
                       eff_sy, eff_flip_x, eff_flip_y);
                }
            }
        }

        if (push_scissor) {
            if (!masks_only) {
                flush_ui_quads();
            }
            if (push_poly_mask && !ui_mask_stack.empty()) {
                ui_mask_stack.pop_back();
            }
            scissor_stack.pop_back();
            if (!masks_only) {
                apply_hw_scissor(scissor_stack.empty() ? nullptr : &scissor_stack.back());
            }
        }
    };

    if (dump_all_canvases) {
        for (const auto& rc : root_canvases) {
            ui_scale = compute_canvas_scale_factor(rc.go, vw, vh);
            canvas_ref_ppu = compute_canvas_ref_ppu(rc.go);
            pref_memo.clear();
            walk_ui(walk_ui, rc.go, root_rect, rc.anc_alpha, rc.anc_interact, rc.anc_blocks,
                    &root_rect, 0.0f, 0, /*dump_tree=*/true, false, true, ui_scale, ui_scale, false,
                    false);
        }
        return;
    }
    if (dump_single_go) {
        ui_scale = compute_canvas_scale_factor(dump_only_go, vw, vh);
        canvas_ref_ppu = compute_canvas_ref_ppu(dump_only_go);
        pref_memo.clear();
        walk_ui(walk_ui, dump_only_go, root_rect, 1.0f, true, true, &root_rect, 0.0f, 0,
                /*dump_tree=*/true, false, true, ui_scale, ui_scale, false, false);
        return;
    }

    auto overlay_before = [](const DeferredOverlayCanvas& ov, const RootCanvasItem& rc) {
        if (std::fabs(ov.cam_depth - rc.cam_depth) > 1e-4f) {
            return ov.cam_depth < rc.cam_depth;
        }
        if (ov.sorting_layer_id != rc.sorting_layer_id) {
            return ov.sorting_layer_id < rc.sorting_layer_id;
        }
        return ov.sorting_order < rc.sorting_order;
    };
    auto flush_overlays_before = [&](const RootCanvasItem* next_rc) {
        while (!deferred_overlays.empty()) {
            std::stable_sort(
                deferred_overlays.begin(), deferred_overlays.end(),
                [](const DeferredOverlayCanvas& a, const DeferredOverlayCanvas& b) {
                    if (std::fabs(a.cam_depth - b.cam_depth) > 1e-4f) {
                        return a.cam_depth < b.cam_depth;
                    }
                    if (a.sorting_layer_id != b.sorting_layer_id) {
                        return a.sorting_layer_id < b.sorting_layer_id;
                    }
                    return a.sorting_order < b.sorting_order;
                });
            if (next_rc && !overlay_before(deferred_overlays.front(), *next_rc)) break;
            const DeferredOverlayCanvas ov = deferred_overlays.front();
            deferred_overlays.erase(deferred_overlays.begin());
            ui_scale = ov.scale_x;
            cur_cam_depth = ov.cam_depth;
            cur_sorting_layer_id = ov.sorting_layer_id;
            next_rel_depth = 0;
            pref_memo.clear();
            canvas_hits_start = out_ui_hits ? out_ui_hits->size() : 0u;
            walk_ui(walk_ui, ov.go, ov.parent_rect, ov.alpha, ov.interact, ov.blocks, &ov.rect,
                    ov.rot, 1, /*dump_tree=*/false, false, true, ov.scale_x, ov.scale_y, ov.flip_x,
                    ov.flip_y);
        }
    };

    for (const auto& rc : root_canvases) {
        flush_overlays_before(&rc);
        if (!masks_only && draw_world_before_canvas) {
            flush_ui_quads();
            draw_world_before_canvas(&rc);
        }
        ui_scale = compute_canvas_scale_factor(rc.go, vw, vh);
        canvas_ref_ppu = compute_canvas_ref_ppu(rc.go);
        cur_cam_depth = rc.cam_depth;
        cur_sorting_layer_id = rc.sorting_layer_id;
        next_rel_depth = 0;
        pref_memo.clear();
        canvas_hits_start = out_ui_hits ? out_ui_hits->size() : 0u;
        walk_ui(walk_ui, rc.go, root_rect, rc.anc_alpha, rc.anc_interact, rc.anc_blocks,
                &root_rect, 0.0f, 0, /*dump_tree=*/false, false, true, ui_scale, ui_scale, false,
                false);
    }
    if (!masks_only && draw_world_before_canvas) {
        flush_ui_quads();
        draw_world_before_canvas(nullptr);
    }
    flush_overlays_before(nullptr);
    if (!masks_only) {
        flush_ui_quads();
    }
}

bool PlayerFrameRenderer::render_camera_to_rt(RenderBackend& backend, proscenia_script_host_t* host,
                                              const NativeAssetObject& cam,
                                              NativeAssetObject& target_rt, int frame_idx) {
    return render_camera_to_rt_impl(backend, host, cam, target_rt, frame_idx,
                                    /*recursion_depth=*/0, /*prefer_gpu_rt=*/false);
}

bool PlayerFrameRenderer::render_camera_to_rt_impl(RenderBackend& backend,
                                                   proscenia_script_host_t* host,
                                                   const NativeAssetObject& cam,
                                                   NativeAssetObject& target_rt, int frame_idx,
                                                   int recursion_depth, bool prefer_gpu_rt) {
    if (cam.class_id != 20 || target_rt.class_id != 84 || target_rt.rt_width <= 0 ||
        target_rt.rt_height <= 0) {
        return false;
    }
    current_frame_idx_ = frame_idx;
    const uint32_t mask = static_cast<uint32_t>(cam.cam_culling_mask);
    const bool includes_default_layer = (mask & 1u) != 0u;
    const FrameCamInfo ci = make_frame_cam_info(&cam);
    uint32_t rw = 1u;
    uint32_t rh = 1u;
    if (!includes_default_layer && ci.ortho && last_rt_w_ > 0u && last_rt_h_ > 0u) {
        compute_capped_temp_rt_size(target_rt.rt_width, target_rt.rt_height, last_rt_w_,
                                    last_rt_h_, config_.max_rt_dim, rw, rh);
    } else {
        rw = static_cast<uint32_t>(
            std::clamp<int32_t>(target_rt.rt_width, 1, static_cast<int32_t>(config_.max_rt_dim)));
        rh = static_cast<uint32_t>(
            std::clamp<int32_t>(target_rt.rt_height, 1, static_cast<int32_t>(config_.max_rt_dim)));
    }
    const float vw = static_cast<float>(rw);
    const float vh = static_cast<float>(rh);

    // Collect active ScreenSpaceCamera / WorldSpace canvases explicitly assigned to `cam` whose
    // layer matches `cam.cam_culling_mask`. Never draw ScreenSpaceOverlay or other-camera canvases.
    // Basis: public Unity Camera.Render() & Canvas.renderMode / Canvas.worldCamera documentation.
    std::vector<RootCanvasItem> rt_canvases;
    {
        std::vector<RootCanvasItem> all_canvases = collect_sorted_root_canvases(bridge_.objects());
        for (auto& rc : all_canvases) {
            if (!rc.cv || !rc.go) continue;
            if (rc.render_mode == 0) continue;
            if (rc.cv->canvas_world_camera != &cam) continue;
            const uint32_t cv_layer_bit = 1u << (static_cast<uint32_t>(rc.go->layer) & 31u);
            if ((mask & cv_layer_bit) == 0u) continue;
            rt_canvases.push_back(rc);
        }
    }

    // Skip offscreen Layer-12 (non-Default-layer ortho, no canvas) Camera.Render() calls when
    // `target_rt` is not referenced by any in-frustum MeshRenderer or ImmediateMeshDraw of a
    // visible camera, active SpriteRenderer, background material, or active RawImage. Prevents
    // rendering 20+ off-camera courtroom characters and uploading 500+ MB of unused 8K BC7 atlases.
    const bool is_layer_rt_pass = (!includes_default_layer && ci.ortho && rt_canvases.empty());
    if (is_layer_rt_pass) {
        bool referenced_visible = false;
        bool referenced_anywhere = false;
        if (!bg_materials_.empty()) {
            for (const auto* mat : bg_materials_) {
                if (bridge_.get_material_texture(mat, "_MainTex") == &target_rt ||
                    bridge_.get_material_texture(mat, "_TransitionTex") == &target_rt) {
                    referenced_visible = true;
                    referenced_anywhere = true;
                    break;
                }
            }
        }
        std::vector<FrameCamInfo> viewer_cams;
        // Collect target_rt and any downstream destination RTs that blit from target_rt.
        std::unordered_set<const NativeAssetObject*> rt_closure;
        rt_closure.insert(&target_rt);
        bool closure_grew = true;
        while (closure_grew) {
            closure_grew = false;
            for (const auto& [dst_rt, srcs] : rt_blit_sources_) {
                if (!dst_rt || rt_closure.contains(dst_rt)) continue;
                for (const auto* s : srcs) {
                    if (rt_closure.contains(s)) {
                        rt_closure.insert(dst_rt);
                        closure_grew = true;
                        break;
                    }
                }
            }
        }
        if (!referenced_visible) {
            for (const auto& up : bridge_.objects()) {
                const auto* vc = up.get();
                if (!vc || vc == &cam || vc->class_id != 20 || !vc->enabled ||
                    !is_hierarchy_active(vc->owner_go)) {
                    continue;
                }
                const uint32_t vm = static_cast<uint32_t>(vc->cam_culling_mask);
                if (((vm & 1u) == 0u) && vc->cam_ortho) continue; // skip sibling layer-RT cams
                viewer_cams.push_back(make_frame_cam_info(vc));
            }
            const auto imm_snap = bridge_detail::get_immediate_mesh_draws_snapshot(&bridge_);
            for (const auto& im : imm_snap) {
                if (im.is_depth_only || im.positions.empty() || im.indices.size() < 3u) continue;
                if (im.tint.a * im.opacity <= 0.005f) continue;
                const bool match_main = (im.main_tex && rt_closure.contains(im.main_tex));
                const bool match_trans = (im.trans_tex && im.trans_progress > 0.005f &&
                                          rt_closure.contains(im.trans_tex));
                if (!match_main && !match_trans) continue;
                referenced_anywhere = true;
                Mat4d world_m{};
                for (int k = 0; k < 16; ++k) world_m.m[k] = static_cast<double>(im.matrix[k]);
                const uint32_t imm_lb = 1u << (static_cast<uint32_t>(im.layer) & 31u);
                for (const auto& vci : viewer_cams) {
                    if (im.camera && im.camera != vci.cam) continue;
                    if (!im.camera && (static_cast<uint32_t>(vci.culling_mask) & imm_lb) == 0u) {
                        continue;
                    }
                    FrameWorldMeshItem probe_wm{};
                    probe_wm.positions = &im.positions;
                    probe_wm.world = world_m;
                    probe_wm.cam = vci;
                    const auto* vrt = vci.cam ? vci.cam->cam_target_texture : nullptr;
                    const float tw = (vrt && vrt->rt_width > 0)
                                         ? static_cast<float>(vrt->rt_width)
                                         : static_cast<float>(last_rt_w_ ? last_rt_w_ : 2560u);
                    const float th = (vrt && vrt->rt_height > 0)
                                         ? static_cast<float>(vrt->rt_height)
                                         : static_cast<float>(last_rt_h_ ? last_rt_h_ : 1440u);
                    if (is_world_mesh_in_frustum(probe_wm, tw, th)) {
                        referenced_visible = true;
                        break;
                    }
                }
                if (referenced_visible) break;
            }
        }
        if (!referenced_visible) {
            for (const auto& up : bridge_.objects()) {
                const auto* obj = up.get();
                if (!obj || !obj->owner_go || !is_hierarchy_active(obj->owner_go)) continue;
                if (obj->class_id == 212 && obj->renderer_enabled && obj->sr_color.a > 0.01f &&
                    obj->sr_sprite && obj->sr_sprite->class_id == 213 &&
                    obj->sr_sprite->sprite_texture &&
                    rt_closure.contains(obj->sr_sprite->sprite_texture)) {
                    referenced_visible = true;
                    break;
                }
                if (obj->ui_has_graphic && obj->ui_is_raw_image) {
                    const auto* raw_live = host ? bridge_.read_live_ui_texture(host, *obj) : nullptr;
                    if ((obj->ui_texture && rt_closure.contains(obj->ui_texture)) ||
                        (raw_live && rt_closure.contains(raw_live))) {
                        referenced_visible = true;
                        break;
                    }
                }
                if (obj->class_id == 23 && obj->renderer_enabled) {
                    auto matches_rt = [&](const NativeAssetObject* t) {
                        return t && rt_closure.contains(t);
                    };
                    bool uses_rt = matches_rt(bridge_.get_renderer_texture(obj, "_MainTex")) ||
                                   matches_rt(bridge_.get_renderer_texture(obj, "_BaseMap"));
                    if (!uses_rt) {
                        const auto* m = bridge_.get_renderer_material(obj);
                        if (m && (matches_rt(bridge_.get_material_texture(m, "_MainTex")) ||
                                  matches_rt(bridge_.get_material_texture(m, "_BaseMap")) ||
                                  matches_rt(bridge_.get_material_texture(m, "_TransitionTex")))) {
                            uses_rt = true;
                        }
                    }
                    if (!uses_rt) {
                        for (const auto* sm : obj->renderer_materials) {
                            if (sm &&
                                (matches_rt(bridge_.get_material_texture(sm, "_MainTex")) ||
                                 matches_rt(bridge_.get_material_texture(sm, "_BaseMap")) ||
                                 matches_rt(bridge_.get_material_texture(sm, "_TransitionTex")))) {
                                uses_rt = true;
                                break;
                            }
                        }
                    }
                    if (!uses_rt) continue;
                    referenced_anywhere = true;
                    const auto* mesh_nat = bridge_.find_mesh_filter_mesh(obj->owner_go);
                    const auto* md = mesh_nat ? bridge_.get_mesh_data(mesh_nat) : nullptr;
                    if (!md || md->positions.empty()) {
                        referenced_visible = true;
                        break;
                    }
                    const uint32_t lb = 1u << (obj->owner_go->layer & 31u);
                    const Mat4d wm_mat = compute_world_mat4d(obj->owner_go);
                    for (const auto& vci : viewer_cams) {
                        if ((static_cast<uint32_t>(vci.culling_mask) & lb) == 0u) continue;
                        FrameWorldMeshItem probe_wm{};
                        probe_wm.positions = &md->positions;
                        probe_wm.world = wm_mat;
                        probe_wm.cam = vci;
                        const auto* vrt = vci.cam ? vci.cam->cam_target_texture : nullptr;
                        const float tw = (vrt && vrt->rt_width > 0)
                                             ? static_cast<float>(vrt->rt_width)
                                             : static_cast<float>(last_rt_w_ ? last_rt_w_ : 2560u);
                        const float th = (vrt && vrt->rt_height > 0)
                                             ? static_cast<float>(vrt->rt_height)
                                             : static_cast<float>(last_rt_h_ ? last_rt_h_ : 1440u);
                        if (is_world_mesh_in_frustum(probe_wm, tw, th)) {
                            referenced_visible = true;
                            break;
                        }
                    }
                    if (referenced_visible) break;
                }
            }
        }
        // Skip when target_rt is either:
        // (a) bound to scene renderers/meshes that are all off-frustum (e.g. off-camera 8K
        //     character layer RTs), or
        // (b) completely unreferenced AND the camera's culling mask has no active drawable
        //     SpriteRenderers / MeshRenderers / ImmediateMeshDraws to render.
        // Imperative scratch composites (e.g. active layer sprites rendered into a fresh RT
        // before immediate assignment/readback) still execute cleanly.
        if (referenced_anywhere && !referenced_visible) {
            return true;
        }
        if (!referenced_visible) {
            bool has_matching_content = false;
            for (const auto& up : bridge_.objects()) {
                const auto* o = up.get();
                if (!o || !o->owner_go || !is_hierarchy_active(o->owner_go)) continue;
                const uint32_t lb = 1u << (static_cast<uint32_t>(o->owner_go->layer) & 31u);
                if ((mask & lb) == 0u) continue;
                if (o->class_id == 212 && o->renderer_enabled && o->sr_color.a > 0.01f &&
                    ((o->sr_sprite && o->sr_sprite->class_id == 213) ||
                     o->sr_builtin_white_sprite ||
                     (o->sr_has_size && o->sr_size.x > 0.0f && o->sr_size.y > 0.0f))) {
                    has_matching_content = true;
                    break;
                }
                if (o->class_id == 23 && o->renderer_enabled &&
                    bridge_.find_mesh_filter_mesh(o->owner_go) != nullptr) {
                    has_matching_content = true;
                    break;
                }
            }
            if (!has_matching_content) {
                return true;
            }
        }
    }

    // If this camera composites offscreen RenderTextures (e.g. a Witch Trial ScreenCanvas RawImage
    // displaying RenderTexture_1 from a 3D perspective stage camera) and any active offscreen
    // camera's targetTexture has not yet been rendered, render that sub-camera first.
    if (recursion_depth == 0 && (!rt_canvases.empty() || includes_default_layer)) {
        std::vector<std::pair<const NativeAssetObject*, NativeAssetObject*>> missing_rt_cams;
        for (const auto& up : bridge_.objects()) {
            const auto* sub_cam = up.get();
            if (!sub_cam || sub_cam == &cam || sub_cam->class_id != 20 || !sub_cam->enabled ||
                !is_hierarchy_active(sub_cam->owner_go)) {
                continue;
            }
            auto* sub_rt = sub_cam->cam_target_texture;
            if (!sub_rt || sub_rt == &target_rt || sub_rt->class_id != 84 ||
                sub_rt->rt_width <= 0 || sub_rt->rt_height <= 0) {
                continue;
            }
            const auto gpu_it = cam_rt_gpu_.find(sub_rt);
            const bool has_gpu =
                (gpu_it != cam_rt_gpu_.end() && gpu_it->second.handle != kNullTextureHandle);
            if (!has_gpu && sub_rt->runtime_rgba.empty()) {
                missing_rt_cams.emplace_back(sub_cam, sub_rt);
            }
        }
        std::stable_sort(missing_rt_cams.begin(), missing_rt_cams.end(),
                         [](const auto& a, const auto& b) {
                             return a.first->cam_depth < b.first->cam_depth;
                         });
        for (const auto& [sub_cam, sub_rt] : missing_rt_cams) {
            (void)render_camera_to_rt_impl(backend, host, *sub_cam, *sub_rt, frame_idx,
                                           recursion_depth + 1, /*prefer_gpu_rt=*/true);
        }
    }

    std::vector<SceneLightInfo> active_lights;
    if (!ci.ortho) {
        active_lights = collect_active_scene_lights(bridge_);
    }

    std::vector<FrameWorldMeshItem> meshes;
    for (const auto& up : bridge_.objects()) {
        const auto* mr = up.get();
        if (!mr || mr->class_id != 23 || !mr->renderer_enabled || !mr->owner_go ||
            !is_hierarchy_active(mr->owner_go)) {
            continue;
        }
        const uint32_t layer_bit = 1u << (static_cast<uint32_t>(mr->owner_go->layer) & 31u);
        if ((mask & layer_bit) == 0u) continue;
        const auto* mesh_nat = bridge_.find_mesh_filter_mesh(mr->owner_go);
        if (!mesh_nat) continue;
        const auto* md = bridge_.get_mesh_data(mesh_nat);
        if (!md || md->positions.empty() || md->indices.size() < 3u) continue;
        const auto* mat = bridge_.get_renderer_material(mr);
        const auto* tex = bridge_.get_renderer_texture(mr, "_MainTex");
        if (!tex) tex = bridge_.get_renderer_texture(mr, "_BaseMap");
        if (mat) {
            const auto* trans_tex = bridge_.get_material_texture(mat, "_TransitionTex");
            const float trans_prog =
                bridge_.get_material_float(mat, "_TransitionProgress").value_or(0.0f);
            if (trans_tex && (trans_tex->class_id == 28 || trans_tex->class_id == 84) &&
                trans_prog >= 0.5f) {
                tex = trans_tex;
            }
        }
        const std::string mlow = mat ? to_lower_ascii(mat->name_utf8) : "";
        if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos ||
            mlow.find("depthmask") != std::string::npos) {
            continue;
        }
        const float opacity = material_ignores_opacity_prop(mat)
                                  ? 1.0f
                                  : bridge_.get_renderer_float(mr, "_Opacity").value_or(1.0f);
        if (opacity <= 0.005f) continue;
        std::optional<Color> opt_col = bridge_.get_renderer_color(mr, "_Color");
        if (!opt_col) opt_col = bridge_.get_renderer_color(mr, "_TintColor");
        if (!opt_col) opt_col = bridge_.get_renderer_color(mr, "_BaseColor");
        const Color mult_col =
            bridge_.get_renderer_color(mr, "_MultiplyColor").value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
        const Color scr_col =
            bridge_.get_renderer_color(mr, "_ScreenColor").value_or(Color{0.0f, 0.0f, 0.0f, 0.0f});
        BlendMode blend = BlendMode::Alpha;
        if (mlow.find("additive") != std::string::npos) blend = BlendMode::Additive;
        else if (mlow.find("multiply") != std::string::npos) blend = BlendMode::Multiply;
        else if (mlow.find("screen") != std::string::npos) blend = BlendMode::Screen;

        const Mat4d world_m = compute_world_mat4d(mr->owner_go);
        const size_t sub_count = md->sub_meshes.empty() ? 1u : md->sub_meshes.size();
        for (size_t si = 0; si < sub_count; ++si) {
            const size_t idx_start = md->sub_meshes.empty() ? 0u : md->sub_meshes[si].first;
            const size_t idx_count =
                md->sub_meshes.empty() ? md->indices.size() : md->sub_meshes[si].second;
            if (idx_count < 3u || idx_start >= md->indices.size()) continue;
            const NativeAssetObject* sub_mat =
                (si < mr->renderer_materials.size() && mr->renderer_materials[si])
                    ? mr->renderer_materials[si]
                    : mat;
            const NativeAssetObject* sub_tex = tex;
            float sub_op = opacity;
            Color sub_col = opt_col.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
            BlendMode sub_blend = blend;
            if (si > 0u && sub_mat != mat) {
                const std::string smlow = sub_mat ? to_lower_ascii(sub_mat->name_utf8) : "";
                if (smlow == "mask" || smlow.find("maskbuffer") != std::string::npos ||
                    smlow.find("depthmask") != std::string::npos) {
                    continue;
                }
                sub_tex = sub_mat ? bridge_.get_material_texture(sub_mat, "_MainTex") : nullptr;
                if (!sub_tex && sub_mat) {
                    sub_tex = bridge_.get_material_texture(sub_mat, "_BaseMap");
                }
                std::optional<Color> sc =
                    sub_mat ? bridge_.get_material_color(sub_mat, "_Color") : std::nullopt;
                if (!sc && sub_mat) sc = bridge_.get_material_color(sub_mat, "_TintColor");
                if (!sc && sub_mat) sc = bridge_.get_material_color(sub_mat, "_BaseColor");
                sub_col = sc.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
                sub_op = (sub_mat && !material_ignores_opacity_prop(sub_mat))
                             ? bridge_.get_material_float(sub_mat, "_Opacity").value_or(1.0f)
                             : 1.0f;
                sub_blend = BlendMode::Alpha;
                if (smlow.find("additive") != std::string::npos) sub_blend = BlendMode::Additive;
                else if (smlow.find("multiply") != std::string::npos) sub_blend = BlendMode::Multiply;
                else if (smlow.find("screen") != std::string::npos) sub_blend = BlendMode::Screen;
            }
            if (sub_col.a * sub_op <= 0.005f) continue;
            if (sub_tex == &target_rt) continue;
            const bool sub_has_valid_tex =
                (sub_tex && (sub_tex->class_id == 28 || sub_tex->class_id == 84));
            if (!sub_has_valid_tex && (ci.ortho || !sub_mat)) continue;
            if (sub_has_valid_tex && !ensure_gpu_texture_obj(backend, sub_tex, -1, frame_idx)) {
                continue;
            }
            const int32_t sub_cull =
                sub_mat ? bridge_.get_material_int(sub_mat, "_Cull").value_or(0) : 0;
            const int32_t sub_stencil =
                sub_mat ? bridge_.get_material_int(sub_mat, "_StencilComp").value_or(8) : 8;
            Vec2 uv_scale{1.0f, 1.0f};
            Vec2 uv_offset{0.0f, 0.0f};
            if (sub_mat) {
                if (!bridge_.get_material_tex_st(sub_mat, "_BaseMap", uv_scale, uv_offset)) {
                    (void)bridge_.get_material_tex_st(sub_mat, "_MainTex", uv_scale, uv_offset);
                }
            }
            const bool uv_tiled = (std::fabs(uv_scale.x - 1.0f) > 1e-3f ||
                                   std::fabs(uv_scale.y - 1.0f) > 1e-3f ||
                                   std::fabs(uv_offset.x) > 1e-3f ||
                                   std::fabs(uv_offset.y) > 1e-3f);
            std::optional<float> tone_opt =
                (si == 0u) ? bridge_.get_renderer_float(mr, "_ToneIntensity") : std::nullopt;
            if (!tone_opt && sub_mat) {
                tone_opt = bridge_.get_material_float(sub_mat, "_ToneIntensity");
            }
            if (tone_opt && *tone_opt > 0.001f) {
                const NativeAssetObject* tone_tex =
                    (si == 0u) ? bridge_.get_renderer_texture(mr, "_ToneTex") : nullptr;
                if (!tone_tex && sub_mat) {
                    tone_tex = bridge_.get_material_texture(sub_mat, "_ToneTex");
                }
                sub_col = apply_tone_intensity(sub_col, *tone_opt, resolve_tone_lut_tint(tone_tex));
            }
            const bool is_lit_mat = [&]() -> bool {
                if (!sub_mat || (sub_tex && sub_tex->class_id == 84)) return false;
                if (tone_opt.has_value()) return false;
                const std::string smlow = to_lower_ascii(sub_mat->name_utf8);
                if (smlow.find("unlit") != std::string::npos ||
                    smlow.find("maskabletransparent") != std::string::npos) {
                    return false;
                }
                return bridge_.get_material_float(sub_mat, "_Smoothness").has_value() ||
                       bridge_.get_material_float(sub_mat, "_Glossiness").has_value() ||
                       bridge_.get_material_float(sub_mat, "_Metallic").has_value() ||
                       bridge_.get_material_texture(sub_mat, "_BumpMap") != nullptr ||
                       bridge_.get_material_texture(sub_mat, "_MetallicGlossMap") != nullptr ||
                       bridge_.get_material_float(sub_mat, "_ReceiveShadows").value_or(0.0f) > 0.5f;
            }();
            const Color sub_emissive =
                sub_mat ? bridge_.get_material_color(sub_mat, "_EmissionColor")
                              .value_or(Color{0.0f, 0.0f, 0.0f, 0.0f})
                        : Color{0.0f, 0.0f, 0.0f, 0.0f};
            meshes.push_back(FrameWorldMeshItem{
                mr, &md->positions, &md->uvs, &md->colors, &md->indices, sub_mat,
                sub_has_valid_tex ? sub_tex : nullptr, ci, world_m, sub_op, mr->sorting_layer_id,
                mr->sorting_order, mr->instance_id * 16 + static_cast<int32_t>(si), sub_col,
                mult_col, scr_col, sub_blend, false, {}, kNullTextureHandle, sub_stencil, idx_start,
                idx_count, sub_cull, uv_scale, uv_offset, uv_tiled || !ci.ortho,
                !ci.ortho && is_lit_mat, layer_bit, sub_emissive});
        }
    }
    const std::vector<bridge_detail::ImmediateMeshDraw> imm_draws =
        bridge_detail::get_immediate_mesh_draws_snapshot(&bridge_);
    for (size_t ii = 0; ii < imm_draws.size(); ++ii) {
        const auto& im = imm_draws[ii];
        if (im.is_depth_only || im.positions.empty() || im.indices.size() < 3u) continue;
        if (im.tint.a * im.opacity <= 0.005f) continue;
        if (im.camera && im.camera != &cam) continue;
        const uint32_t imm_layer_bit = 1u << (static_cast<uint32_t>(im.layer) & 31u);
        if (!im.camera && (mask & imm_layer_bit) == 0u) continue;
        const std::string mlow = to_lower_ascii(im.mat_name);
        if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos) continue;
        BlendMode blend = BlendMode::Alpha;
        if (mlow.find("additive") != std::string::npos) blend = BlendMode::Additive;
        else if (mlow.find("multiply") != std::string::npos) blend = BlendMode::Multiply;
        else if (mlow.find("screen") != std::string::npos) blend = BlendMode::Screen;
        Mat4d world{};
        for (int k = 0; k < 16; ++k) world.m[k] = static_cast<double>(im.matrix[k]);
        Color imm_tint = im.tint;
        if (im.material) {
            if (auto tone_opt = bridge_.get_material_float(im.material, "_ToneIntensity");
                tone_opt && *tone_opt > 0.001f) {
                const auto* tone_tex = bridge_.get_material_texture(im.material, "_ToneTex");
                imm_tint =
                    apply_tone_intensity(imm_tint, *tone_opt, resolve_tone_lut_tint(tone_tex));
            }
        }
        auto push_imm = [&](const NativeAssetObject* tex_ptr, float extra_a) {
            if (!tex_ptr || tex_ptr == &target_rt ||
                (tex_ptr->class_id != 28 && tex_ptr->class_id != 84)) {
                return;
            }
            const float eff_op = im.opacity * extra_a;
            if (imm_tint.a * eff_op <= 0.005f) return;
            if (!ensure_gpu_texture_obj(backend, tex_ptr, -1, frame_idx)) return;
            meshes.push_back(FrameWorldMeshItem{
                nullptr, &im.positions, &im.uvs, &im.colors, &im.indices, im.material, tex_ptr, ci,
                world, eff_op, 0, 0, 1000000 + static_cast<int32_t>(ii), imm_tint,
                Color{1.0f, 1.0f, 1.0f, 1.0f}, Color{0.0f, 0.0f, 0.0f, 0.0f}, blend, false, {},
                kNullTextureHandle, im.stencil_comp, 0u, im.indices.size(), 0, Vec2{1.0f, 1.0f},
                Vec2{0.0f, 0.0f}, false, false, imm_layer_bit, Color{0.0f, 0.0f, 0.0f, 0.0f}});
        };
        const float prog = std::clamp(im.trans_progress, 0.0f, 1.0f);
        if (im.trans_tex && prog >= 0.999f) {
            push_imm(im.trans_tex, 1.0f);
        } else if (im.trans_tex && prog > 0.001f) {
            push_imm(im.main_tex, 1.0f - prog);
            push_imm(im.trans_tex, prog);
        } else {
            push_imm(im.main_tex, 1.0f);
        }
    }
    std::stable_sort(meshes.begin(), meshes.end(),
                     [&](const FrameWorldMeshItem& a, const FrameWorldMeshItem& b) {
                         if (a.sorting_layer_id != b.sorting_layer_id) {
                             return a.sorting_layer_id < b.sorting_layer_id;
                         }
                         if (a.sort_order != b.sort_order) {
                             return a.sort_order < b.sort_order;
                         }
                         double avz = a.world.wz();
                         double bvz = b.world.wz();
                         if (!ci.ortho) {
                             double avx = 0.0, avy = 0.0, bvx = 0.0, bvy = 0.0;
                             ci.world_to_view(a.world.m[12], a.world.m[13], a.world.m[14], avx, avy,
                                              avz);
                             ci.world_to_view(b.world.m[12], b.world.m[13], b.world.m[14], bvx, bvy,
                                              bvz);
                         }
                         if (std::fabs(avz - bvz) > 1e-6) return avz > bvz;
                         return a.tie_id < b.tie_id;
                     });

    struct RtSpriteItem {
        const NativeAssetObject* sr = nullptr;
        const GpuTextureEntry* te = nullptr;
        Mat4d world{};
        float wx = 0.0f, wy = 0.0f, wz = 0.0f;
        double view_z = 0.0;
        float sx = 1.0f, sy = 1.0f, rot = 0.0f;
    };
    std::vector<RtSpriteItem> sprites;
    for (const auto& up : bridge_.objects()) {
        const auto* sr = up.get();
        if (!sr || sr->class_id != 212 || !sr->renderer_enabled || !sr->owner_go ||
            !is_hierarchy_active(sr->owner_go) || sr->sr_color.a <= 0.01f) {
            continue;
        }
        const bool has_valid_sprite = (sr->sr_sprite && sr->sr_sprite->class_id == 213);
        const bool allow_solid =
            sr->sr_builtin_white_sprite ||
            (sr->sr_has_size && sr->sr_size.x > 0.0f && sr->sr_size.y > 0.0f);
        if (!has_valid_sprite && !allow_solid) continue;
        const uint32_t layer_bit = 1u << (static_cast<uint32_t>(sr->owner_go->layer) & 31u);
        if ((mask & layer_bit) == 0u) continue;
        const GpuTextureEntry* te = nullptr;
        if (has_valid_sprite) {
            const auto* sp = sr->sr_sprite;
            te = ensure_gpu_texture_obj(backend, sp->sprite_texture, -1, frame_idx);
            if (!te) {
                te = ensure_gpu_texture(backend, sp->sprite_tex_file_key, sp->sprite_tex_path_id,
                                        -1, frame_idx);
            }
        }
        if (!te && !allow_solid) continue;
        RtSpriteItem item{};
        item.sr = sr;
        item.te = te;
        item.world = compute_world_mat4d(sr->owner_go);
        compute_world_trs_2d(sr->owner_go, item.wx, item.wy, item.wz, item.sx, item.sy, item.rot);
        double vx = 0.0, vy = 0.0, vz = item.wz;
        ci.world_to_view(item.world.m[12], item.world.m[13], item.world.m[14], vx, vy, vz);
        item.view_z = vz;
        sprites.push_back(item);
    }
    std::stable_sort(sprites.begin(), sprites.end(),
                     [&](const RtSpriteItem& a, const RtSpriteItem& b) {
                         if (a.sr->sorting_layer_id != b.sr->sorting_layer_id) {
                             return a.sr->sorting_layer_id < b.sr->sorting_layer_id;
                         }
                         if (a.sr->sorting_order != b.sr->sorting_order) {
                             return a.sr->sorting_order < b.sr->sorting_order;
                         }
                         return !ci.ortho ? (a.view_z > b.view_z) : (a.wz > b.wz);
                     });

    // Pre-render custom polygon UI Masks (e.g. Witch Trial split-screen Quadrilateral masks) and
    // sub-viewport RectMask2D clips into R8 RenderTargets BEFORE begin_offscreen_frame() so
    // backends like SDL_gpu never nest begin_render_target() or scale scissor rects against the
    // swapchain inside an offscreen frame. Backends that don't implement
    // begin_offscreen_render_target() (e.g. Android GLES) fall back cleanly to inline R8 + scissor.
    std::unordered_map<const NativeAssetObject*, TextureHandle> pre_ui_masks;
    bool allow_inline_mask_rt = true;
    bool use_hw_scissor = true;
    PlayerFrameStats dummy_stats{};
    const PlayerFrameDiag no_diag{};
    if (!rt_canvases.empty()) {
        std::vector<PreUiMaskRequest> collected_masks;
        render_ui_canvases(backend, host, vw, vh, rw, rh, frame_idx, rt_canvases, {}, nullptr,
                           dummy_stats, no_diag, mask, nullptr, false, false, &collected_masks);
        if (!collected_masks.empty()) {
            while (thumb_mask_rt_pool_.size() < collected_masks.size()) {
                thumb_mask_rt_pool_.push_back(kNullTextureHandle);
                thumb_mask_rt_sizes_.emplace_back(0u, 0u);
            }
            bool all_pre_ok = true;
            for (size_t mi = 0; mi < collected_masks.size(); ++mi) {
                if (!collected_masks[mi].go || collected_masks[mi].verts.size() < 3u ||
                    collected_masks[mi].indices.size() < 3u) {
                    continue;
                }
                if (thumb_mask_rt_pool_[mi] == kNullTextureHandle ||
                    thumb_mask_rt_sizes_[mi].first != rw ||
                    thumb_mask_rt_sizes_[mi].second != rh) {
                    if (thumb_mask_rt_pool_[mi] != kNullTextureHandle) {
                        backend.destroy_texture(thumb_mask_rt_pool_[mi]);
                        thumb_mask_rt_pool_[mi] = kNullTextureHandle;
                    }
                    if (auto rtr = backend.create_render_target(rw, rh, true); rtr) {
                        thumb_mask_rt_pool_[mi] = rtr.value();
                        thumb_mask_rt_sizes_[mi] = {rw, rh};
                    }
                }
                const TextureHandle mh = thumb_mask_rt_pool_[mi];
                if (mh == kNullTextureHandle ||
                    !backend.begin_offscreen_render_target(mh, Color{0.0f, 0.0f, 0.0f, 0.0f})) {
                    all_pre_ok = false;
                    break;
                }
                Draw2DOptions mopts{};
                backend.draw_indexed_triangles_ex(kNullTextureHandle, collected_masks[mi].verts,
                                                  collected_masks[mi].indices, mopts);
                if (!backend.end_offscreen_render_target()) {
                    all_pre_ok = false;
                    break;
                }
                pre_ui_masks[collected_masks[mi].go] = mh;
            }
            if (all_pre_ok) {
                allow_inline_mask_rt = false;
                use_hw_scissor = false;
            } else {
                pre_ui_masks.clear();
                allow_inline_mask_rt = true;
                use_hw_scissor = true;
            }
        }
    }

    const Color fallback_clear =
        includes_default_layer ? Color{0.0f, 0.0f, 0.0f, 1.0f} : Color{0.0f, 0.0f, 0.0f, 0.0f};
    const Color clear_col =
        (cam.cam_clear_flags == 1 || cam.cam_clear_flags == 2) ? cam.cam_bg_color : fallback_clear;
    // Fast zero-readback GPU RenderTarget path for non-Default-layer offscreen cameras (e.g.
    // Naninovel LayeredCharacter Layer-12 compositing into 1500x3000 RTs) and lazy sub-camera RTs;
    // Default-layer cameras (e.g. Save thumbnail capture followed by Texture2D.ReadPixels) keep
    // the CPU readback path.
    const bool want_gpu_direct =
        prefer_gpu_rt || (!includes_default_layer && ci.ortho && rt_canvases.empty());
    bool gpu_direct_rt = false;
    if (want_gpu_direct) {
        auto& slot = cam_rt_gpu_[&target_rt];
        if (slot.handle == kNullTextureHandle || slot.width != rw || slot.height != rh) {
            if (slot.handle != kNullTextureHandle) {
                backend.destroy_texture(slot.handle);
                cam_rt_bytes_ = (cam_rt_bytes_ >= slot.gpu_bytes)
                                    ? (cam_rt_bytes_ - slot.gpu_bytes)
                                    : 0u;
            }
            auto rtr = backend.create_render_target(rw, rh, false);
            if (rtr) {
                const size_t rt_bytes = static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u;
                cam_rt_bytes_ += rt_bytes;
                slot = CamRtEntry{rtr.value(), rw, rh, frame_idx, slot.last_sampled_frame, rt_bytes};
            } else {
                slot = CamRtEntry{};
            }
        }
        if (slot.handle != kNullTextureHandle &&
            backend.begin_offscreen_render_target(slot.handle, clear_col)) {
            slot.last_frame = frame_idx;
            gpu_direct_rt = true;
        }
    }
    if (!gpu_direct_rt && !backend.begin_offscreen_frame(rw, rh, clear_col)) {
        return false;
    }

    if (includes_default_layer && ci.ortho && !bg_materials_.empty()) {
        std::unordered_set<const NativeAssetObject*> skip_bg_mats;
        for (const auto& wm : meshes) {
            if (wm.mat) skip_bg_mats.insert(wm.mat);
        }
        auto draw_bg_rt = [&](const GpuTextureEntry& tex, const Color& col) {
            const float src_aspect =
                static_cast<float>(tex.width) / static_cast<float>(std::max(1u, tex.height));
            const float dst_aspect = vw / std::max(1.0f, vh);
            float qw = vw, qh = vh, qx = 0.0f, qy = 0.0f;
            if (src_aspect > dst_aspect) {
                qw = vh * src_aspect;
                qx = (vw - qw) * 0.5f;
            } else {
                qh = vw / src_aspect;
                qy = (vh - qh) * 0.5f;
            }
            backend.draw_quad(QuadDrawCmd{tex.handle, Rect{qx, qy, qw, qh},
                                          Rect{0.0f, 0.0f, 1.0f, 1.0f}, col});
        };
        for (const auto* mat : bg_materials_) {
            if (skip_bg_mats.contains(mat)) continue;
            const auto* main_nat = bridge_.get_material_texture(mat, "_MainTex");
            if (main_nat && main_nat->name_utf8.find(" 00") != std::string::npos &&
                main_nat->rt_height > main_nat->rt_width) {
                continue;
            }
            const auto* trans_nat = bridge_.get_material_texture(mat, "_TransitionTex");
            const float progress = std::clamp(
                bridge_.get_material_float(mat, "_TransitionProgress").value_or(0.0f), 0.0f, 1.0f);
            auto tint_opt = bridge_.get_material_color(mat, "_TintColor");
            if (!tint_opt) tint_opt = bridge_.get_material_color(mat, "_Color");
            Color tint = tint_opt.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
            if (!tint_opt) {
                if (auto op = bridge_.get_material_float(mat, "_Opacity")) {
                    tint.a = std::clamp(op.value(), 0.0f, 1.0f);
                }
            }
            tint.a = std::clamp(tint.a, 0.0f, 1.0f);
            if (tint.a <= 0.002f) continue;
            auto lookup_tex = [&](const NativeAssetObject* tn) -> const GpuTextureEntry* {
                if (!tn || tn->file_key.empty() || tn->path_id == 0) return nullptr;
                const auto* e =
                    ensure_gpu_texture(backend, tn->file_key, tn->path_id, -1, frame_idx);
                return (e && e->width >= 256u && e->height >= 256u) ? e : nullptr;
            };
            const auto* main_e = lookup_tex(main_nat);
            const auto* trans_e = lookup_tex(trans_nat);
            if (trans_e && progress >= 0.999f) {
                draw_bg_rt(*trans_e, tint);
            } else if (trans_e && progress > 0.001f) {
                if (main_e) {
                    draw_bg_rt(*main_e, Color{tint.r, tint.g, tint.b, tint.a * (1.0f - progress)});
                }
                draw_bg_rt(*trans_e, Color{tint.r, tint.g, tint.b, tint.a * progress});
            } else if (main_e) {
                draw_bg_rt(*main_e, tint);
            }
        }
    }

    auto ensure_wm_tex = [&](const NativeAssetObject* tex_obj) -> const GpuTextureEntry* {
        return ensure_gpu_texture_obj(backend, tex_obj, -1, frame_idx);
    };
    auto draw_rt_sprite = [&](const RtSpriteItem& ws) {
        const auto* sp =
            (ws.sr->sr_sprite && ws.sr->sr_sprite->class_id == 213) ? ws.sr->sr_sprite : nullptr;
        const float ppu =
            (sp && sp->sprite_pixels_to_units > 0.0f) ? sp->sprite_pixels_to_units : 100.0f;
        const float unit_w =
            (ws.sr->sr_has_size && ws.sr->sr_size.x > 0.0f)
                ? ws.sr->sr_size.x
                : (sp && sp->sprite_rect.width > 0.0f ? sp->sprite_rect.width / ppu : 1.0f);
        const float unit_h =
            (ws.sr->sr_has_size && ws.sr->sr_size.y > 0.0f)
                ? ws.sr->sr_size.y
                : (sp && sp->sprite_rect.height > 0.0f ? sp->sprite_rect.height / ppu : 1.0f);
        const Vec2 pivot = sp ? sp->sprite_pivot : Vec2{0.5f, 0.5f};
        Draw2DOptions sopts{};
        Color sr_tint = ws.sr->sr_color;
        resolve_sprite_renderer_draw_options(bridge_, ws.sr, sp, ws.te, kNullTextureHandle,
                                             /*allow_sprite_mask=*/false, sopts, sr_tint);
        if (!ci.ortho) {
            const double lx0 = -static_cast<double>(unit_w * pivot.x);
            const double lx1 = static_cast<double>(unit_w * (1.0f - pivot.x));
            const double ly0 = -static_cast<double>(unit_h * pivot.y);
            const double ly1 = static_cast<double>(unit_h * (1.0f - pivot.y));
            Rect uv = (ws.te && sp)
                          ? sprite_rect_to_top_down_uv(sp->sprite_rect, ws.te->width, ws.te->height)
                          : Rect{0.0f, 0.0f, 1.0f, 1.0f};
            apply_sprite_material_tex_st(bridge_, ws.sr, uv);
            if (ws.sr->sr_flip_x) { uv.x += uv.width; uv.width = -uv.width; }
            if (ws.sr->sr_flip_y) { uv.y += uv.height; uv.height = -uv.height; }
            const float u0 = uv.x, u1 = uv.x + uv.width;
            const float v0 = uv.y, v1 = uv.y + uv.height;
            const double corners[4][2]{{lx0, ly1}, {lx1, ly1}, {lx1, ly0}, {lx0, ly0}};
            const float uvs[4][2]{{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}};
            const double near_z = static_cast<double>(ci.near_clip);
            const double fov_rad =
                static_cast<double>(ci.fov_deg) * (3.14159265358979323846 / 180.0);
            const double fy = 1.0 / std::tan(fov_rad * 0.5);
            const double fx =
                fy / (static_cast<double>(vw) / std::max(1.0, static_cast<double>(vh)));
            std::array<Vertex2D, 4> qv{};
            for (size_t k = 0; k < 4u; ++k) {
                double wx = 0.0, wy = 0.0, wz = 0.0;
                ws.world.transform_point(corners[k][0], corners[k][1], 0.0, wx, wy, wz);
                double vx = 0.0, vy = 0.0, vz = 0.0;
                ci.world_to_view(wx, wy, wz, vx, vy, vz);
                if (vz < near_z) return;
                const float sx = static_cast<float>(vw * 0.5 * (1.0 + (vx * fx) / vz));
                const float sy = static_cast<float>(vh * 0.5 * (1.0 - (vy * fy) / vz));
                qv[k] = Vertex2D{sx, sy, uvs[k][0], uvs[k][1], sr_tint};
            }
            static constexpr std::array<uint32_t, 6> kQuadIdx{0u, 1u, 2u, 0u, 2u, 3u};
            backend.draw_indexed_triangles_ex(ws.te ? ws.te->handle : kNullTextureHandle, qv,
                                              kQuadIdx, sopts);
            return;
        }
        const float px_per_unit = vh / (2.0f * ci.ortho_size);
        const float sw_px = unit_w * std::fabs(ws.sx) * px_per_unit;
        const float sh_px = unit_h * std::fabs(ws.sy) * px_per_unit;
        const float cx = vw * 0.5f + (ws.wx - ci.cx) * px_per_unit;
        const float cy = vh * 0.5f - (ws.wy - ci.cy) * px_per_unit;
        const float qx = cx - sw_px * pivot.x;
        const float qy = cy - sh_px * (1.0f - pivot.y);
        const bool has_border =
            sp && (sp->sprite_border.x > 0.0f || sp->sprite_border.y > 0.0f ||
                   sp->sprite_border.z > 0.0f || sp->sprite_border.w > 0.0f);
        if (ws.te && sp && ws.sr->sr_draw_mode == 1 && has_border) {
            std::vector<UiQuadItem> sliced_quads;
            sliced_quads.reserve(9u);
            const float slice_scale = (ppu > 1e-3f) ? (px_per_unit / ppu) : 1.0f;
            append_nine_slice_quads(sliced_quads, ws.te->handle, Rect{qx, qy, sw_px, sh_px},
                                    sp->sprite_rect, sp->sprite_border, ws.te->width, ws.te->height,
                                    slice_scale, sr_tint, 1.0f, ws.rot);
            if (sopts.blend == BlendMode::Alpha && sopts.mask_texture == kNullTextureHandle) {
                submit_ui_quads(backend, sliced_quads);
            } else {
                for (const auto& sq : sliced_quads) {
                    submit_ortho_sprite_quad(backend, sq.texture, sq.screen_rect, sq.uv, sq.tint,
                                             sq.rotation_rad, sopts);
                }
            }
            return;
        }
        Rect uv = (ws.te && sp)
                      ? sprite_rect_to_top_down_uv(sp->sprite_rect, ws.te->width, ws.te->height)
                      : Rect{0.0f, 0.0f, 1.0f, 1.0f};
        apply_sprite_material_tex_st(bridge_, ws.sr, uv);
        if (ws.sr->sr_flip_x || ws.sx < 0.0f) {
            uv.x += uv.width;
            uv.width = -uv.width;
        }
        if (ws.sr->sr_flip_y || ws.sy < 0.0f) {
            uv.y += uv.height;
            uv.height = -uv.height;
        }
        submit_ortho_sprite_quad(backend, ws.te ? ws.te->handle : kNullTextureHandle,
                                 Rect{qx, qy, sw_px, sh_px}, uv, sr_tint, ws.rot, sopts);
    };

    size_t next_mesh = 0u;
    size_t next_sprite = 0u;
    auto sprite_before_mesh = [](const RtSpriteItem& ws, const FrameWorldMeshItem& wm) -> bool {
        if (ws.sr->sorting_layer_id != wm.sorting_layer_id) {
            return ws.sr->sorting_layer_id < wm.sorting_layer_id;
        }
        if (ws.sr->sorting_order != wm.sort_order) {
            return ws.sr->sorting_order < wm.sort_order;
        }
        return static_cast<double>(ws.wz) > wm.world.wz();
    };
    auto draw_world_before_canvas = [&](const RootCanvasItem* rc) {
        auto mesh_before = [&](const FrameWorldMeshItem& wm) -> bool {
            if (!rc) return true;
            if (wm.sorting_layer_id != rc->sorting_layer_id) {
                return wm.sorting_layer_id < rc->sorting_layer_id;
            }
            return wm.sort_order < rc->sorting_order;
        };
        auto sprite_before = [&](const RtSpriteItem& ws) -> bool {
            if (!rc) return true;
            if (ws.sr->sorting_layer_id != rc->sorting_layer_id) {
                return ws.sr->sorting_layer_id < rc->sorting_layer_id;
            }
            return ws.sr->sorting_order < rc->sorting_order;
        };
        while (true) {
            const bool have_m = next_mesh < meshes.size() && mesh_before(meshes[next_mesh]);
            const bool have_s = next_sprite < sprites.size() && sprite_before(sprites[next_sprite]);
            if (!have_m && !have_s) break;
            if (have_s && (!have_m || sprite_before_mesh(sprites[next_sprite], meshes[next_mesh]))) {
                draw_rt_sprite(sprites[next_sprite++]);
            } else {
                const auto& first_wm = meshes[next_mesh];
                if (!ci.ortho && first_wm.mask_rt == kNullTextureHandle) {
                    const int32_t batch_layer = first_wm.sorting_layer_id;
                    std::vector<const FrameWorldMeshItem*> batch_items;
                    while (next_mesh < meshes.size() && mesh_before(meshes[next_mesh]) &&
                           meshes[next_mesh].sorting_layer_id == batch_layer &&
                           meshes[next_mesh].mask_rt == kNullTextureHandle) {
                        batch_items.push_back(&meshes[next_mesh++]);
                    }
                    draw_perspective_mesh_items(backend, mesh_verts_, dummy_stats, ensure_wm_tex,
                                                active_lights, batch_items, vw, vh);
                } else {
                    draw_world_mesh_item(backend, mesh_verts_, dummy_stats, ensure_wm_tex,
                                         meshes[next_mesh++], vw, vh);
                }
            }
        }
    };

    if (!rt_canvases.empty()) {
        render_ui_canvases(backend, host, vw, vh, rw, rh, frame_idx, rt_canvases,
                           draw_world_before_canvas, nullptr, dummy_stats, no_diag, mask,
                           pre_ui_masks.empty() ? nullptr : &pre_ui_masks, allow_inline_mask_rt,
                           use_hw_scissor);
    } else {
        draw_world_before_canvas(nullptr);
    }

    if (gpu_direct_rt) {
        if (!backend.end_offscreen_render_target()) {
            return false;
        }
        std::vector<uint8_t>().swap(target_rt.runtime_rgba);
        // Preserve logical RenderTexture dimensions (target_rt.rt_width/rt_height) seen by
        // managed code so pooled Layer-12 character RTs are never invalidated and reallocated
        // every frame when GPU backing resolution is capped by compute_capped_temp_rt_size().
        ++target_rt.runtime_tex_gen;
        return true;
    }

    std::vector<uint8_t> rgba;
    if (!backend.end_offscreen_frame_readback(rgba)) {
        return false;
    }
    if (auto it = cam_rt_gpu_.find(&target_rt); it != cam_rt_gpu_.end()) {
        if (it->second.handle != kNullTextureHandle) {
            backend.destroy_texture(it->second.handle);
        }
        cam_rt_bytes_ =
            (cam_rt_bytes_ >= it->second.gpu_bytes) ? (cam_rt_bytes_ - it->second.gpu_bytes) : 0u;
        cam_rt_views_.erase(&target_rt);
        cam_rt_gpu_.erase(it);
    }
    target_rt.runtime_rgba = std::move(rgba);
    target_rt.rt_width = static_cast<int32_t>(rw);
    target_rt.rt_height = static_cast<int32_t>(rh);
    target_rt.runtime_rgba_bottom_up = false;
    ++target_rt.runtime_tex_gen;
    return true;
}

void PlayerFrameRenderer::dump_memory_stats() const {
    size_t mask_bytes = 0u;
    for (const auto& [w, h] : mask_rt_sizes_) mask_bytes += static_cast<size_t>(w) * h;
    size_t thumb_mask_bytes = 0u;
    for (const auto& [w, h] : thumb_mask_rt_sizes_) thumb_mask_bytes += static_cast<size_t>(w) * h;
    const size_t sm_bytes = static_cast<size_t>(sprite_mask_rt_w_) * sprite_mask_rt_h_;
    const size_t um_bytes = static_cast<size_t>(ui_mask_rt_w_) * ui_mask_rt_h_;
    size_t sdf_bytes = 0u;
    for (const auto& [k, f] : sdf_fonts_) {
        (void)k;
        if (f) sdf_bytes += f->inline_atlas.size();
    }
    std::printf("[MEM-RENDERER] frame=%lld gpu_tex=%zu(%.2fMB) cam_rt=%zu(%.2fMB) "
                "text_tex=%zu(%.2fMB) mask_pool=%zu(%.2fMB) thumb_mask=%zu(%.2fMB) "
                "sm_rt=%ux%u(%.2fMB) ui_rt=%ux%u(%.2fMB) sdf=%zu(%.2fMB)\n",
                static_cast<long long>(current_frame_idx_), gpu_textures_.size(),
                static_cast<double>(gpu_tex_bytes_) / (1024.0 * 1024.0), cam_rt_gpu_.size(),
                static_cast<double>(cam_rt_bytes_) / (1024.0 * 1024.0), text_textures_.size(),
                static_cast<double>(text_tex_bytes_) / (1024.0 * 1024.0), mask_rt_pool_.size(),
                static_cast<double>(mask_bytes) / (1024.0 * 1024.0), thumb_mask_rt_pool_.size(),
                static_cast<double>(thumb_mask_bytes) / (1024.0 * 1024.0), sprite_mask_rt_w_,
                sprite_mask_rt_h_, static_cast<double>(sm_bytes) / (1024.0 * 1024.0), ui_mask_rt_w_,
                ui_mask_rt_h_, static_cast<double>(um_bytes) / (1024.0 * 1024.0), sdf_fonts_.size(),
                static_cast<double>(sdf_bytes) / (1024.0 * 1024.0));
    std::vector<std::pair<size_t, std::string>> top_tex;
    for (const auto& [k, e] : gpu_textures_) {
        if (e.gpu_bytes >= 2u * 1024u * 1024u) {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "\"%s\" %ux%u last=%lld evict=%d", e.name.c_str(),
                          e.width, e.height, static_cast<long long>(e.last_frame),
                          e.evictable ? 1 : 0);
            top_tex.emplace_back(e.gpu_bytes, buf);
        }
    }
    std::sort(top_tex.begin(), top_tex.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < std::min<size_t>(20u, top_tex.size()); ++i) {
        std::printf("  [MEM-TEX] %.2fMB %s\n",
                    static_cast<double>(top_tex[i].first) / (1024.0 * 1024.0),
                    top_tex[i].second.c_str());
    }
    std::vector<std::pair<size_t, std::string>> top_rt;
    for (const auto& [obj, e] : cam_rt_gpu_) {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "\"%s\" id=%d %ux%u last=%lld sampled=%lld",
                      obj ? obj->name_utf8.c_str() : "?", obj ? obj->instance_id : 0, e.width,
                      e.height, static_cast<long long>(e.last_frame),
                      static_cast<long long>(e.last_sampled_frame));
        top_rt.emplace_back(e.gpu_bytes, buf);
    }
    std::sort(top_rt.begin(), top_rt.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < std::min<size_t>(40u, top_rt.size()); ++i) {
        std::printf("  [MEM-CAMRT] %.2fMB %s\n",
                    static_cast<double>(top_rt[i].first) / (1024.0 * 1024.0),
                    top_rt[i].second.c_str());
    }
    // Print how many active Renderers/Materials/RawImages reference each cached cam RT.
    for (const auto& up : bridge_.objects()) {
        const auto* obj = up.get();
        if (!obj) continue;
        if (obj->class_id == 23 && obj->renderer_enabled && obj->owner_go &&
            is_hierarchy_active(obj->owner_go)) {
            const auto* m = bridge_.get_renderer_material(obj);
            const auto* t0 = bridge_.get_renderer_texture(obj, "_MainTex");
            const auto* t1 = m ? bridge_.get_material_texture(m, "_TransitionTex") : nullptr;
            if ((t0 && t0->class_id == 84) || (t1 && t1->class_id == 84)) {
                std::printf("  [MEM-RT-USE] MR go=\"%s\" main_rt=%d trans_rt=%d prog=%.2f\n",
                            obj->owner_go->name_utf8.c_str(),
                            (t0 && t0->class_id == 84) ? t0->instance_id : 0,
                            (t1 && t1->class_id == 84) ? t1->instance_id : 0,
                            m ? bridge_.get_material_float(m, "_TransitionProgress").value_or(0.0f)
                              : 0.0f);
            }
        } else if (obj->class_id == 21 &&
                   (obj->name_utf8.find("Transitional") != std::string::npos ||
                    obj->name_utf8.find("Character") != std::string::npos ||
                    obj->name_utf8.find("Layered") != std::string::npos)) {
            const auto* t0 = bridge_.get_material_texture(obj, "_MainTex");
            const auto* t1 = bridge_.get_material_texture(obj, "_TransitionTex");
            if ((t0 && t0->class_id == 84) || (t1 && t1->class_id == 84)) {
                std::printf("  [MEM-RT-USE] MAT \"%s\" main_rt=%d trans_rt=%d prog=%.2f\n",
                            obj->name_utf8.c_str(),
                            (t0 && t0->class_id == 84) ? t0->instance_id : 0,
                            (t1 && t1->class_id == 84) ? t1->instance_id : 0,
                            bridge_.get_material_float(obj, "_TransitionProgress").value_or(0.0f));
            }
        } else if (obj->ui_has_graphic && obj->ui_is_raw_image && obj->owner_go &&
                   obj->ui_texture && obj->ui_texture->class_id == 84) {
            std::printf("  [MEM-RT-USE] RawImage go=\"%s\" active=%d rt=%d (%dx%d)\n",
                        obj->owner_go->name_utf8.c_str(), is_hierarchy_active(obj->owner_go) ? 1 : 0,
                        obj->ui_texture->instance_id, obj->ui_texture->rt_width,
                        obj->ui_texture->rt_height);
        }
    }
}

} // namespace proscenia
