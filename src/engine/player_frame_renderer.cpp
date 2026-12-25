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
#include "proscenia/engine/tmp_sdf_font.hpp"
#include "proscenia/engine/ui_layout.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"

namespace proscenia {

namespace {

struct SpriteTrimPadding {
    bool resolved = false;
    bool has_trim = false;
    float orig_w = 0.0f;
    float orig_h = 0.0f;
    float left_frac = 0.0f;
    float top_frac = 0.0f;
    float w_frac = 1.0f;
    float h_frac = 1.0f;
};

const SpriteTrimPadding* lookup_sprite_trim_padding(AssetDatabase& assets,
                                                    const NativeAssetObject* sp) {
    static std::unordered_map<const NativeAssetObject*, SpriteTrimPadding> sp_cache;
    static std::unordered_map<std::string, SpriteAtlasAsset> atlas_cache;
    if (!sp || sp->class_id != 213 || sp->file_key.empty() || sp->path_id == 0) return nullptr;
    auto& entry = sp_cache[sp];
    if (entry.resolved) return entry.has_trim ? &entry : nullptr;
    entry.resolved = true;

    auto sf_r = assets.load_file(sp->file_key);
    if (!sf_r || !sf_r.value()) return nullptr;
    auto obj_r = assets.find_object(*sf_r.value(), sp->path_id);
    if (!obj_r || obj_r.value().payload.empty()) return nullptr;
    auto dec_r = decode_sprite(obj_r.value().payload, sf_r.value()->file.header.big_endian);
    if (!dec_r) return nullptr;
    const auto& sd = dec_r.value();
    if (sd.rect.width <= 0.5f || sd.rect.height <= 0.5f || sd.sprite_atlas.path_id == 0) {
        return nullptr;
    }

    auto aref_r = assets.resolve_pptr(*sf_r.value(), sd.sprite_atlas);
    if (!aref_r || !aref_r.value().file || !aref_r.value().object ||
        aref_r.value().object->class_id != 687078895) {
        return nullptr;
    }
    const std::string akey =
        aref_r.value().file->key + "#" + std::to_string(aref_r.value().object->path_id);
    auto ait = atlas_cache.find(akey);
    if (ait == atlas_cache.end()) {
        auto ar = decode_sprite_atlas(aref_r.value().payload,
                                      aref_r.value().file->file.unity_version,
                                      aref_r.value().file->file.header.big_endian);
        if (!ar) return nullptr;
        ait = atlas_cache.emplace(akey, std::move(ar.value())).first;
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

} // namespace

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
    failed_textures_.clear();
    for (auto& [k, e] : cam_rt_gpu_) {
        (void)k;
        if (e.handle != kNullTextureHandle) backend.destroy_texture(e.handle);
    }
    cam_rt_gpu_.clear();
    cam_rt_views_.clear();
    for (auto h : mask_rt_pool_) {
        if (h != kNullTextureHandle) backend.destroy_texture(h);
    }
    mask_rt_pool_.clear();
    mask_rt_sizes_.clear();
    for (auto& [k, e] : text_textures_) {
        (void)k;
        if (e.handle != kNullTextureHandle) backend.destroy_texture(e.handle);
    }
    text_textures_.clear();
    text_size_cache_.clear();
    bg_materials_.clear();
    active_bg_key_.clear();
    loading_hold_until_ms_ = 0;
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
    const int32_t max_dim = static_cast<int32_t>(std::max<uint32_t>(64u, config_.max_texture_dim));
    if (!meta_r || meta_r.value().width < 1 || meta_r.value().height < 1 ||
        meta_r.value().width > max_dim || meta_r.value().height > max_dim) {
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
    auto dec_r =
        assets_.decode_texture_rgba8(*sf_r.value(), meta_r.value(), ref_r.value().payload);
    if (!dec_r) {
        if (config_.log_texture_failures) {
            std::printf("[TEX-FAIL] %s name=\"%s\" %dx%d fmt=%s(%d): %s\n", key.c_str(),
                        meta_r.value().name.c_str(), meta_r.value().width, meta_r.value().height,
                        texture_format_name(meta_r.value().texture_format),
                        meta_r.value().texture_format, dec_r.error().message.c_str());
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
    ++tex_uploaded_;
    auto [it, _] = gpu_textures_.emplace(
        key, GpuTextureEntry{th_r.value(), dec_r.value().width, dec_r.value().height,
                             meta_r.value().name, frame_idx});
    if (config_.log_texture_uploads) {
        std::printf("[TEX] uploaded \"%s\" (%s) %ux%u fmt=%s name_id=%d frame=%d\n",
                    meta_r.value().name.c_str(), key.c_str(), dec_r.value().width,
                    dec_r.value().height, texture_format_name(meta_r.value().texture_format),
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
            auto& slot = cam_rt_views_[tex_nat];
            slot = GpuTextureEntry{it->second.handle, it->second.width, it->second.height,
                                   tex_nat->name_utf8, frame_idx};
            return &slot;
        }
        return nullptr;
    }
    if (!tex_nat->runtime_rgba.empty() && tex_nat->rt_width > 0 && tex_nat->rt_height > 0) {
        const std::string key = "rt#" + std::to_string(tex_nat->instance_id) + "#" +
                                std::to_string(tex_nat->runtime_tex_gen);
        if (auto it = gpu_textures_.find(key); it != gpu_textures_.end()) {
            it->second.last_frame = frame_idx;
            return &it->second;
        }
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
        auto [it, _] = gpu_textures_.emplace(
            key, GpuTextureEntry{th_r.value(), w, h, tex_nat->name_utf8, frame_idx});
        return &it->second;
    }
    if (!tex_nat->file_key.empty() && tex_nat->path_id != 0) {
        return ensure_gpu_texture(backend, tex_nat->file_key, tex_nat->path_id, name_id, frame_idx);
    }
    return nullptr;
}

void PlayerFrameRenderer::upload_queued_textures(RenderBackend& backend, int frame_idx) {
    for (const auto& req : tex_queue_) {
        const auto* entry =
            req.tex_ptr ? ensure_gpu_texture_obj(backend, req.tex_ptr, req.name_id, frame_idx)
                        : ensure_gpu_texture(backend, req.file_key, req.path_id, req.name_id,
                                             frame_idx);
        const std::string_view pname = bridge_.shader_prop_name(req.name_id);
        const bool is_bg_slot =
            (pname == "_MainTex" || pname == "_TransitionTex" || pname.empty());
        if (entry && is_bg_slot && entry->width >= 256u && entry->height >= 256u) {
            if (entry->width >= 640u || active_bg_key_.empty()) {
                active_bg_key_ =
                    req.file_key.empty()
                        ? ("rt#" + std::to_string(req.tex_ptr ? req.tex_ptr->instance_id : 0) +
                           "#" +
                           std::to_string(req.tex_ptr ? req.tex_ptr->runtime_tex_gen : 0))
                        : (req.file_key + "#" + std::to_string(req.path_id));
                if (req.mat_ptr &&
                    std::find(bg_materials_.begin(), bg_materials_.end(), req.mat_ptr) ==
                        bg_materials_.end()) {
                    bg_materials_.push_back(req.mat_ptr);
                }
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
        static_cast<uint32_t>(std::clamp(std::round(px_size), 10.0f, 160.0f));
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
        if (out_baked_rgb) *out_baked_rgb = want_mixed_rgb;
        return &it->second;
    }
    if (text_textures_.size() > 512u) {
        for (auto& [k, e] : text_textures_) {
            (void)k;
            backend.destroy_texture(e.handle);
        }
        text_textures_.clear();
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
    auto [it, _] = text_textures_.emplace(key, TextTextureEntry{th_r.value(), tw, th});
    if (out_baked_rgb) *out_baked_rgb = baked_rgb;
    return &it->second;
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

PlayerFrameStats PlayerFrameRenderer::render_frame(RenderBackend& backend,
                                                   proscenia_script_host_t* host, float vw,
                                                   float vh, uint32_t rt_w, uint32_t rt_h,
                                                   int frame_idx, int64_t total_ms,
                                                   std::vector<UiHitEntry>& out_ui_hits,
                                                   const PlayerFrameDiag& diag,
                                                   const std::function<void()>& on_begin_scene_pass) {
    PlayerFrameStats stats{};
    out_ui_hits.clear();

    // 1. Collect active cameras (for world-space MeshRenderer & Camera.targetTexture passes).
    struct CamInfo {
        const NativeAssetObject* cam = nullptr;
        float depth = 0.0f;
        int32_t culling_mask = -1;
        bool ortho = true;
        float ortho_size = 5.0f;
        float cx = 0.0f;
        float cy = 0.0f;
    };
    std::vector<CamInfo> active_cams;
    for (const auto& up : bridge_.objects()) {
        const auto* c = up.get();
        if (!c || c->class_id != 20 || !c->enabled || !is_hierarchy_active(c->owner_go)) continue;
        CamInfo ci{};
        ci.cam = c;
        ci.depth = c->cam_depth;
        ci.culling_mask = c->cam_culling_mask;
        ci.ortho = c->cam_ortho;
        ci.ortho_size = c->cam_ortho_size > 0.01f ? c->cam_ortho_size : 5.0f;
        float cz = 0.0f, sx = 1.0f, sy = 1.0f, rot = 0.0f;
        compute_world_trs_2d(c->owner_go, ci.cx, ci.cy, cz, sx, sy, rot);
        active_cams.push_back(ci);
    }

    // 2. Collect world-space 2D MeshRenderers (Live2D Cubism / Spine) and immediate Graphics.DrawMesh.
    struct WorldMeshItem {
        const NativeAssetObject* mr = nullptr;
        const std::vector<Vec3>* positions = nullptr;
        const std::vector<Vec2>* uvs = nullptr;
        const std::vector<Color>* colors = nullptr;
        const std::vector<uint32_t>* indices = nullptr;
        const NativeAssetObject* mat = nullptr;
        const NativeAssetObject* tex = nullptr;
        CamInfo cam{};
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
    };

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
        std::optional<float> opt_op = bridge_.get_renderer_float(mr, "_Opacity");
        std::optional<Color> opt_col = bridge_.get_renderer_color(mr, "_Color");
        if (!opt_col) opt_col = bridge_.get_renderer_color(mr, "_TintColor");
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
        if (!tex || (tex->class_id != 28 && tex->class_id != 84)) continue;
        const std::string mlow = mat ? to_lower_ascii(mat->name_utf8) : "";
        if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos) continue;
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
        CamInfo chosen{};
        bool found = false;
        for (const auto& ci : active_cams) {
            if ((static_cast<uint32_t>(ci.culling_mask) & layer_bit) == 0u) continue;
            if (!found || ci.depth < chosen.depth) {
                chosen = ci;
                found = true;
            }
        }
        if (!found) {
            for (const auto& ci : active_cams) {
                if (ci.ortho && (!found || ci.depth > chosen.depth)) {
                    chosen = ci;
                    found = true;
                }
            }
        }
        if (!found) continue;
        const Color col = opt_col.value_or(Color{1.0f, 1.0f, 1.0f, 1.0f});
        if (col.a * opacity <= 0.005f) continue;
        std::sort(mask_gos.begin(), mask_gos.end());
        mask_gos.erase(std::unique(mask_gos.begin(), mask_gos.end()), mask_gos.end());
        world_meshes.push_back(WorldMeshItem{
            mr, &md->positions, &md->uvs, &md->colors, &md->indices, mat, tex, chosen,
            compute_world_mat4d(mr->owner_go), opacity, mr->sorting_layer_id,
            opt_sort.value_or(mr->sorting_order), mr->instance_id, col, mult_col, scr_col, blend,
            invert_mask, std::move(mask_gos), kNullTextureHandle});
    }

    // 2b. Collect immediate-mode Graphics.DrawMesh calls (e.g. Naninovel TransitionalSpriteRenderer,
    // DicedSpriteCharacter, LayeredCharacter quads).
    std::vector<bridge_detail::ImmediateMeshDraw> imm_draws =
        bridge_detail::drain_immediate_mesh_draws(&bridge_);
    for (size_t ii = 0; ii < imm_draws.size(); ++ii) {
        const auto& im = imm_draws[ii];
        if (im.positions.empty() || im.indices.size() < 3u) continue;
        if (im.tint.a * im.opacity <= 0.005f) continue;
        const std::string mlow = to_lower_ascii(im.mat_name);
        if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos) continue;
        BlendMode blend = BlendMode::Alpha;
        if (mlow.find("additive") != std::string::npos) blend = BlendMode::Additive;
        else if (mlow.find("multiply") != std::string::npos) blend = BlendMode::Multiply;
        else if (mlow.find("screen") != std::string::npos) blend = BlendMode::Screen;

        CamInfo chosen{};
        bool found = false;
        if (im.camera) {
            for (const auto& ci : active_cams) {
                if (ci.cam == im.camera) {
                    chosen = ci;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            const uint32_t layer_bit = 1u << (static_cast<uint32_t>(im.layer) & 31u);
            for (const auto& ci : active_cams) {
                if (ci.cam && ci.cam->cam_target_texture) continue;
                if ((static_cast<uint32_t>(ci.culling_mask) & layer_bit) == 0u) continue;
                if (!found || ci.depth < chosen.depth) {
                    chosen = ci;
                    found = true;
                }
            }
        }
        if (!found) {
            for (const auto& ci : active_cams) {
                if (ci.cam && ci.cam->cam_target_texture) continue;
                if (ci.ortho && (!found || ci.depth < chosen.depth)) {
                    chosen = ci;
                    found = true;
                }
            }
        }
        if (!found && !active_cams.empty()) {
            chosen = active_cams.front();
            found = true;
        }
        if (!found) continue;

        Mat4d world{};
        for (int k = 0; k < 16; ++k) world.m[k] = static_cast<double>(im.matrix[k]);
        auto push_imm = [&](const NativeAssetObject* tex_ptr, float extra_a) {
            if (!tex_ptr || (tex_ptr->class_id != 28 && tex_ptr->class_id != 84)) return;
            const float eff_op = im.opacity * extra_a;
            if (im.tint.a * eff_op <= 0.005f) return;
            world_meshes.push_back(WorldMeshItem{
                nullptr, &im.positions, &im.uvs, &im.colors, &im.indices, im.material, tex_ptr,
                chosen, world, eff_op, 0, 0, 1000000 + static_cast<int32_t>(ii), im.tint,
                Color{1.0f, 1.0f, 1.0f, 1.0f}, Color{0.0f, 0.0f, 0.0f, 0.0f}, blend, false, {},
                kNullTextureHandle});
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
                         const double az = a.world.wz();
                         const double bz = b.world.wz();
                         if (std::fabs(az - bz) > 1e-9) return az > bz;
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

    auto draw_world_mesh_to = [&](const WorldMeshItem& wm, float target_w, float target_h) {
        if (!wm.positions || !wm.indices || wm.positions->empty() || wm.indices->size() < 3u) return;
        const auto* te = ensure_gpu_texture_obj(backend, wm.tex, -1, frame_idx);
        if (!te) return;
        const double ppu =
            static_cast<double>(target_h) / (2.0 * static_cast<double>(wm.cam.ortho_size));
        const size_t vc = wm.positions->size();
        const bool has_uv = (wm.uvs && wm.uvs->size() >= vc);
        const bool has_col = (wm.colors && wm.colors->size() >= vc);
        mesh_verts_.resize(vc);
        for (size_t vi = 0; vi < vc; ++vi) {
            const auto& p = (*wm.positions)[vi];
            double wx = 0.0, wy = 0.0, wz = 0.0;
            wm.world.transform_point(p.x, p.y, p.z, wx, wy, wz);
            const float sx = static_cast<float>(target_w * 0.5 + (wx - wm.cam.cx) * ppu);
            const float sy = static_cast<float>(target_h * 0.5 - (wy - wm.cam.cy) * ppu);
            const float u = has_uv ? (*wm.uvs)[vi].x : 0.0f;
            const float v = has_uv ? (1.0f - (*wm.uvs)[vi].y) : 0.0f;
            const Color vc_col =
                has_col ? (*wm.colors)[vi] : Color{1.0f, 1.0f, 1.0f, 1.0f};
            mesh_verts_[vi] =
                Vertex2D{sx, sy, u, v,
                         Color{wm.color.r * vc_col.r, wm.color.g * vc_col.g,
                               wm.color.b * vc_col.b, wm.color.a * vc_col.a * wm.opacity}};
        }
        Draw2DOptions opts{};
        opts.blend = wm.blend;
        opts.multiply_color = wm.multiply_color;
        opts.screen_color = wm.screen_color;
        opts.premultiplied_texture = false;
        opts.mask_texture = wm.mask_rt;
        opts.invert_mask = wm.invert_mask;
        backend.draw_indexed_triangles_ex(te->handle, mesh_verts_, *wm.indices, opts);
        ++stats.mesh_draws;
    };

    // 3b. Replay dirty immediate-mode GL/Graphics.DrawMeshNow batches into RenderTextures
    // (e.g. Naninovel LayeredActorBehaviour compositing character layers into a RenderTexture).
    {
        std::vector<std::pair<const NativeAssetObject*, bridge_detail::RtDrawNowBatch>> dirty_rts;
        bridge_detail::collect_dirty_rt_draw_batches(&bridge_, dirty_rts);
        for (const auto& [rt, batch] : dirty_rts) {
            if (!rt || rt->class_id != 84 || rt->rt_width <= 0 || rt->rt_height <= 0) continue;
            const uint32_t rw = static_cast<uint32_t>(
                std::clamp<int32_t>(rt->rt_width, 1, static_cast<int32_t>(config_.max_rt_dim)));
            const uint32_t rh = static_cast<uint32_t>(
                std::clamp<int32_t>(rt->rt_height, 1, static_cast<int32_t>(config_.max_rt_dim)));
            auto& slot = cam_rt_gpu_[rt];
            if (slot.handle == kNullTextureHandle || slot.width != rw || slot.height != rh) {
                if (slot.handle != kNullTextureHandle) backend.destroy_texture(slot.handle);
                auto rtr = backend.create_render_target(rw, rh, false);
                if (!rtr) {
                    slot = CamRtEntry{};
                    continue;
                }
                slot = CamRtEntry{rtr.value(), rw, rh, frame_idx};
            }
            slot.last_frame = frame_idx;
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
        std::unordered_set<const NativeAssetObject*> cleared_rts;
        for (const auto& ci : rt_cams) {
            const auto* rt = ci.cam->cam_target_texture;
            const uint32_t rw = static_cast<uint32_t>(
                std::clamp<int32_t>(rt->rt_width, 1, static_cast<int32_t>(config_.max_rt_dim)));
            const uint32_t rh = static_cast<uint32_t>(
                std::clamp<int32_t>(rt->rt_height, 1, static_cast<int32_t>(config_.max_rt_dim)));
            auto& slot = cam_rt_gpu_[rt];
            if (slot.handle == kNullTextureHandle || slot.width != rw || slot.height != rh) {
                if (slot.handle != kNullTextureHandle) backend.destroy_texture(slot.handle);
                auto rtr = backend.create_render_target(rw, rh, false);
                if (!rtr) {
                    slot = CamRtEntry{};
                    continue;
                }
                slot = CamRtEntry{rtr.value(), rw, rh, frame_idx};
            }
            slot.last_frame = frame_idx;
            const bool first_pass = cleared_rts.insert(rt).second;
            const bool do_clear =
                first_pass && (ci.cam->cam_clear_flags == 1 || ci.cam->cam_clear_flags == 2);
            for (const auto& wm : world_meshes) {
                if (wm.cam.cam == ci.cam) {
                    (void)ensure_gpu_texture_obj(backend, wm.tex, -1, frame_idx);
                }
            }
            if (!backend.begin_render_target(slot.handle, do_clear, ci.cam->cam_bg_color)) {
                continue;
            }
            for (const auto& wm : world_meshes) {
                if (wm.cam.cam == ci.cam) {
                    draw_world_mesh_to(wm, static_cast<float>(rw), static_cast<float>(rh));
                }
            }
            backend.end_render_target();
        }
        for (auto it = cam_rt_gpu_.begin(); it != cam_rt_gpu_.end();) {
            if (frame_idx > it->second.last_frame + 600) {
                if (it->second.handle != kNullTextureHandle) {
                    backend.destroy_texture(it->second.handle);
                }
                cam_rt_views_.erase(it->first);
                it = cam_rt_gpu_.erase(it);
            } else {
                ++it;
            }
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
        if (auto it = gpu_textures_.find(active_bg_key_); it != gpu_textures_.end()) {
            draw_bg_tex(it->second, Color{1.0f, 1.0f, 1.0f, 1.0f});
        }
    }

    // 6. World-space 2D SpriteRenderer pass (class_id == 212).
    {
        float cam_x = 0.0f, cam_y = 0.0f, ortho_size = 5.0f;
        bool found_cam = false;
        float best_depth = -1e9f;
        for (const auto& up : bridge_.objects()) {
            const auto* c = up.get();
            if (!c || c->class_id != 20 || !c->enabled || !c->owner_go ||
                !c->owner_go->active_self || c->owner_go->is_prefab_template) {
                continue;
            }
            if (!found_cam || c->cam_depth > best_depth) {
                found_cam = true;
                best_depth = c->cam_depth;
                if (c->cam_ortho && c->cam_ortho_size > 0.01f) ortho_size = c->cam_ortho_size;
                float dummy_z = 0.0f, dsx = 1.0f, dsy = 1.0f, drot = 0.0f;
                compute_world_trs_2d(c->owner_go, cam_x, cam_y, dummy_z, dsx, dsy, drot);
            }
        }
        struct WorldSpriteItem {
            const NativeAssetObject* sr = nullptr;
            float wx = 0.0f, wy = 0.0f, wz = 0.0f;
            float sx = 1.0f, sy = 1.0f, rot = 0.0f;
        };
        std::vector<WorldSpriteItem> world_sprites;
        for (const auto& up : bridge_.objects()) {
            const auto* sr = up.get();
            if (!sr || sr->class_id != 212 || !sr->renderer_enabled || !sr->owner_go ||
                !sr->owner_go->active_self || sr->owner_go->is_prefab_template || !sr->sr_sprite ||
                sr->sr_sprite->class_id != 213 || sr->sr_color.a <= 0.01f) {
                continue;
            }
            WorldSpriteItem item{};
            item.sr = sr;
            compute_world_trs_2d(sr->owner_go, item.wx, item.wy, item.wz, item.sx, item.sy,
                                 item.rot);
            world_sprites.push_back(item);
        }
        if (!world_sprites.empty()) {
            std::stable_sort(world_sprites.begin(), world_sprites.end(),
                             [](const WorldSpriteItem& a, const WorldSpriteItem& b) {
                                 if (a.sr->sorting_layer_id != b.sr->sorting_layer_id) {
                                     return a.sr->sorting_layer_id < b.sr->sorting_layer_id;
                                 }
                                 if (a.sr->sorting_order != b.sr->sorting_order) {
                                     return a.sr->sorting_order < b.sr->sorting_order;
                                 }
                                 return a.wz > b.wz;
                             });
            const float px_per_unit = vh / (2.0f * ortho_size);
            for (const auto& ws : world_sprites) {
                const auto* sp = ws.sr->sr_sprite;
                const auto* te = ensure_gpu_texture_obj(backend, sp->sprite_texture, -1, frame_idx);
                if (!te) {
                    te = ensure_gpu_texture(backend, sp->sprite_tex_file_key,
                                            sp->sprite_tex_path_id, -1, frame_idx);
                }
                if (!te) continue;
                const float ppu =
                    sp->sprite_pixels_to_units > 0.0f ? sp->sprite_pixels_to_units : 100.0f;
                const float sw_px =
                    (sp->sprite_rect.width / ppu) * std::fabs(ws.sx) * px_per_unit;
                const float sh_px =
                    (sp->sprite_rect.height / ppu) * std::fabs(ws.sy) * px_per_unit;
                const float cx = vw * 0.5f + (ws.wx - cam_x) * px_per_unit;
                const float cy = vh * 0.5f - (ws.wy - cam_y) * px_per_unit;
                const float qx = cx - sw_px * sp->sprite_pivot.x;
                const float qy = cy - sh_px * (1.0f - sp->sprite_pivot.y);
                Rect uv = sprite_rect_to_top_down_uv(sp->sprite_rect, te->width, te->height);
                if (ws.sr->sr_flip_x || ws.sx < 0.0f) {
                    uv.x += uv.width;
                    uv.width = -uv.width;
                }
                if (ws.sr->sr_flip_y || ws.sy < 0.0f) {
                    uv.y += uv.height;
                    uv.height = -uv.height;
                }
                backend.draw_quad(QuadDrawCmd{te->handle, Rect{qx, qy, sw_px, sh_px}, uv,
                                              ws.sr->sr_color, ws.rot});
                ++stats.sprite_draws;
            }
        }
    }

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

    std::vector<UiQuadItem> ui_quads;
    std::vector<Rect> scissor_stack;
    const Rect root_rect{0.0f, 0.0f, vw, vh};
    float ui_scale = vh / 1080.0f;
    float canvas_ref_ppu = 100.0f;

    auto current_scissor = [&]() -> const Rect& {
        return scissor_stack.empty() ? root_rect : scissor_stack.back();
    };
    auto flush_ui_quads = [&]() {
        if (!ui_quads.empty()) {
            stats.ui_quads += ui_quads.size();
            submit_ui_quads(backend, ui_quads);
            ui_quads.clear();
        }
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
        for (const auto* c : go->components) {
            if (!c || !c->enabled) continue;
            if (c->layout_group.kind != LayoutGroupKind::None) lg = &c->layout_group;
            if (c->ui_has_text && !txt_comp) txt_comp = c;
            if (c->ui_has_graphic && !c->ui_is_raw_image && !img_comp) img_comp = c;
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
            const float max_tw =
                (!stretched_x && tr->size_delta.x > 16.0f)
                    ? (tr->size_delta.x * ui_scale)
                    : (fallback_rect.width > 32.0f ? fallback_rect.width : 0.0f);
            const Vec2 tsz = measure_text(live, live_fs * ui_scale, max_tw,
                                          bridge_.read_live_ui_font(host, *txt_comp));
            pw = (!stretched_x && tr->size_delta.x > 1.0f) ? std::max(nat.width, tsz.x) : tsz.x;
            ph = (!stretched_y && tr->size_delta.y > 1.0f) ? std::max(nat.height, tsz.y) : tsz.y;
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

    auto walk_ui = [&](auto&& fn, const NativeAssetObject* go, const Rect& parent_rect,
                       float parent_alpha, bool parent_interactable, bool parent_blocks,
                       const Rect* override_rect, float accum_rot, int depth, bool dump_tree,
                       bool inside_interactive, bool allow_override_canvas, float parent_sx,
                       float parent_sy) -> void {
        if (!go || !go->active_self || depth > 24) return;
        const NativeAssetObject* tr = go->transform;
        if (!tr || tr->class_id != 224) return;
        if (depth > 0 && (std::fabs(tr->local_scale.x) < 1e-4f ||
                          std::fabs(tr->local_scale.y) < 1e-4f)) {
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
                        go, ov_rect, comp->canvas_sorting_order, parent_alpha,
                        parent_interactable, parent_blocks, accum_rot, parent_sx, parent_sy});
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
        bool go_has_button = false;
        bool go_has_canvas = false;
        bool go_has_disabled_canvas = false;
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
            if (!comp->enabled) continue;
            if (comp->class_id == 223) go_has_canvas = true;
            if (comp->class_id == 222) {
                cr_cull = comp->cr_cull;
                cr_alpha = comp->cr_alpha;
                cr_color = comp->cr_color;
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
            if (comp->ui_has_rect_mask_2d) has_rect_mask_2d = true;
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
        if ((eff_alpha <= 0.01f || go_has_disabled_canvas) && !dump_tree) return;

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
        if (depth > 0 && (std::fabs(tr->local_scale.x - 1.0f) > 1e-3f ||
                          std::fabs(tr->local_scale.y - 1.0f) > 1e-3f)) {
            const float sx = std::fabs(tr->local_scale.x);
            const float sy = std::fabs(tr->local_scale.y);
            const float px = rect.x + rect.width * tr->pivot.x;
            const float py = rect.y + rect.height * (1.0f - tr->pivot.y);
            rect.width *= sx;
            rect.height *= sy;
            rect.x = px - rect.width * tr->pivot.x;
            rect.y = py - rect.height * (1.0f - tr->pivot.y);
            eff_sx *= sx;
            eff_sy *= sy;
        }
        // When an ancestor RectTransform is rotated (e.g. tilted Smartphone pause menu), rotate
        // this child's position around its parent's pivot so corner buttons (e.g. top-right X)
        // stay anchored to the rotated bezel.
        if (depth > 0 && std::fabs(accum_rot) > 1e-4f && tr->parent && tr->parent->class_id == 224) {
            const float ppx = parent_rect.x + parent_rect.width * tr->parent->pivot.x;
            const float ppy = parent_rect.y + parent_rect.height * (1.0f - tr->parent->pivot.y);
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
        const float eff_rot = accum_rot + quat_to_screen_rotation_rad(tr->local_rotation);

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
                            " t=" + (c->canvas_alpha_touched ? "1" : "0") + "]";
                }
                if (c->ui_has_graphic) {
                    const auto* dsp = c->ui_is_raw_image ? bridge_.read_live_ui_texture(host, *c)
                                                         : bridge_.read_live_ui_sprite(host, *c);
                    const auto dc = bridge_.read_live_ui_color(host, *c, false, false);
                    info += " [Img t=" + std::to_string(c->ui_image_type) +
                            " en=" + (c->enabled ? "1" : "0") +
                            " raw=" + (c->ui_is_raw_image ? "1" : "0") +
                            " pa=" + (c->ui_preserve_aspect ? "1" : "0") +
                            " rt=" + (c->ui_raycast_target ? "1" : "0") +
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
                            " eh=" + (c->layout_group.force_expand_height ? "1" : "0") + "]";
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
                if (c->is_button) info += " [Btn]";
                if (c->is_toggle) info += " [Tgl]";
                if (c->is_dropdown) info += " [Drp]";
                if (c->ui_has_text) {
                    const bool dt = is_tmp_text_component(*c);
                    const auto* df = bridge_.read_live_ui_font(host, *c);
                    const float dfs = bridge_.read_live_ui_font_size(host, *c);
                    const auto dcol = bridge_.read_live_ui_color(host, *c, true, dt);
                    int32_t dmv = -1;
                    float drp = -1.0f;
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
        if (push_scissor) {
            const Rect clipped = intersect_rect(current_scissor(), rect);
            if (clipped.width < 1.0f || clipped.height < 1.0f) return;
            flush_ui_quads();
            scissor_stack.push_back(clipped);
            backend.set_scissor_rect(&clipped);
        }

        const bool next_inside_interactive = inside_interactive || go_has_button;
        if (!dump_tree) {
            const Rect hit_rect = intersect_rect(current_scissor(), rect);
            if (!next_inside_interactive && !cr_cull && cr_alpha > 0.01f && eff_blocks &&
                hit_rect.width > 1.0f && hit_rect.height > 1.0f) {
                const auto comps_snapshot = go->components;
            for (const auto* comp : comps_snapshot) {
                    if (!comp || !comp->enabled || !comp->ui_has_graphic ||
                        !comp->ui_raycast_target) {
                        continue;
                    }
                    if (has_mask && !show_mask_graphic) continue;
                    const Color hit_col = bridge_.read_live_ui_color(host, *comp, false, false);
                    if (hit_col.a * cr_color.a * cr_alpha * eff_alpha > 0.05f) {
                        out_ui_hits.push_back(
                            UiHitEntry{nullptr, false, false, 0, hit_rect, hit_rect, go->name_utf8});
                        break;
                    }
                }
            }

            const auto comps_snapshot = go->components;
            for (const auto* comp : comps_snapshot) {
                if (!comp || !comp->enabled) continue;
                if (comp->is_slider && eff_interact && eff_blocks) {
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
                                const float hh = std::max(
                                    {track.height,
                                     std::fabs(handle_tr->size_delta.y) * csy *
                                         std::fabs(handle_tr->local_scale.y),
                                     40.0f * ui_scale});
                                const float pad = 16.0f * ui_scale;
                                s_hit = Rect{track.x - pad,
                                             track.y + track.height * 0.5f - hh * 0.5f,
                                             track.width + pad * 2.0f, hh};
                            }
                        }
                    }
                    s_hit = intersect_rect(current_scissor(), s_hit);
                    if (s_hit.width > 1.0f && s_hit.height > 1.0f) {
                        const int32_t sdir = bridge_.get_slider_direction(host, *comp);
                        out_ui_hits.push_back(
                            UiHitEntry{comp, false, true, sdir, s_hit, track, go->name_utf8});
                        ++stats.ui_buttons;
                    }
                } else if ((comp->is_button || comp->is_toggle || comp->is_dropdown) &&
                           eff_interact && eff_blocks && hit_rect.width > 1.0f &&
                           hit_rect.height > 1.0f) {
                    out_ui_hits.push_back(
                        UiHitEntry{comp, false, false, 0, hit_rect, hit_rect, go->name_utf8});
                    ++stats.ui_buttons;
                } else if (comp->is_pointer_handler && eff_interact && eff_blocks &&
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
                                out_ui_hits.begin() +
                                static_cast<std::ptrdiff_t>(
                                    std::min(canvas_hits_start, out_ui_hits.size()));
                            out_ui_hits.insert(
                                ins, UiHitEntry{comp, true, false, 0, hit_rect, hit_rect,
                                                go->name_utf8});
                        }
                    } else {
                        insert_ui_pointer_hit(out_ui_hits, canvas_hits_start, comp, go_has_canvas,
                                              hit_rect, go->name_utf8);
                    }
                }

                if (!cr_cull && cr_alpha > 0.01f && comp->ui_has_graphic &&
                    !(has_mask && !show_mask_graphic)) {
                    Color live_col = bridge_.read_live_ui_color(host, *comp, false, false);
                    const NativeAssetObject* raw_live_tex = nullptr;
                    if (comp->ui_is_raw_image) {
                        raw_live_tex = bridge_.read_live_ui_texture(host, *comp);
                        if (raw_live_tex && raw_live_tex->class_id == 84 &&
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
                                if (live_tex->class_id == 84 && config_.flip_rt_v) {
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
                                ? lookup_sprite_trim_padding(assets_, sp)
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
                            const float dcx =
                                (trim_pad->left_frac + trim_pad->w_frac * 0.5f - 0.5f) * ow;
                            const float dcy =
                                (trim_pad->top_frac + trim_pad->h_frac * 0.5f - 0.5f) * oh;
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
                        if (th != kNullTextureHandle && !comp->ui_is_raw_image &&
                            comp->ui_image_type == 1 && sp) {
                            const size_t before = ui_quads.size();
                            append_nine_slice_quads(ui_quads, th, draw_rect, sp->sprite_rect,
                                                    sp->sprite_border, tex_w, tex_h, ui_scale,
                                                    draw_col, eff_alpha, eff_rot);
                            if (ui_quads.size() > before + 1u) ++stats.ui_nine_slices;
                        } else {
                            if (!comp->ui_is_raw_image && comp->ui_image_type == 3 &&
                                comp->ui_fill_amount < 0.999f) {
                                const float f = std::clamp(comp->ui_fill_amount, 0.0f, 1.0f);
                                draw_rect.width *= f;
                                uv.width *= f;
                            }
                            ui_quads.push_back(
                                UiQuadItem{th, draw_rect, uv, draw_col, eff_alpha, eff_rot});
                        }
                    }
                }
                if (!cr_cull && cr_alpha > 0.01f && comp->ui_has_text) {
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
                        const float raw_px = live_fs * ui_scale;
                        const float px =
                            allow_overflow_v
                                ? std::clamp(raw_px, 10.0f, 160.0f)
                                : std::clamp(raw_px, 10.0f, std::max(14.0f, text_rect.height * 0.85f));
                        const float box_w =
                            allow_overflow_h ? std::max(text_rect.width, vw) : text_rect.width;
                        const float box_h =
                            allow_overflow_v ? std::max(text_rect.height, px * 2.5f) : text_rect.height;
                        const UiTextAlign align = map_text_alignment_full(live_al, is_tmp);
                        const auto* font_nat = bridge_.read_live_ui_font(host, *comp);
                        bool baked_rgb = false;
                        Color uniform_rgb{-1.0f, -1.0f, -1.0f, 1.0f};
                        if (const auto* te = get_or_create_text_tex(
                                backend, live, px,
                                static_cast<uint32_t>(std::clamp(box_w, 32.0f, 2048.0f)),
                                static_cast<uint32_t>(std::clamp(box_h, 24.0f, 1024.0f)),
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
                                            Rect{0.0f, 0.0f, 1.0f, 1.0f}, scol, eff_alpha,
                                            eff_rot});
                                    }
                                } else {
                                    ui_quads.push_back(UiQuadItem{
                                        te->handle, Rect{tx + sdx, ty + sdy, tw, th},
                                        Rect{0.0f, 0.0f, 1.0f, 1.0f}, scol, eff_alpha, eff_rot});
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
                                        const bool has_outline =
                                            mlow.find("outline") != std::string::npos;
                                        const bool has_shadow =
                                            mlow.find("shadow") != std::string::npos;
                                        if (has_outline) {
                                            const float d = std::max(1.0f, 1.25f * ui_scale);
                                            const Color ocol{0.0f, 0.0f, 0.0f,
                                                             0.55f * draw_txt_col.a};
                                            const float ox[4]{d, d, -d, -d};
                                            const float oy[4]{d, -d, d, -d};
                                            for (int oi = 0; oi < 4; ++oi) {
                                                ui_quads.push_back(UiQuadItem{
                                                    te->handle,
                                                    Rect{tx + ox[oi], ty + oy[oi], tw, th},
                                                    Rect{0.0f, 0.0f, 1.0f, 1.0f}, ocol, eff_alpha,
                                                    eff_rot});
                                            }
                                        }
                                        if (has_shadow) {
                                            const float sdx = std::max(1.5f, 2.0f * ui_scale);
                                            const float sdy = std::max(2.0f, 2.5f * ui_scale);
                                            const Color scol{0.0f, 0.0f, 0.0f,
                                                             0.60f * draw_txt_col.a};
                                            ui_quads.push_back(UiQuadItem{
                                                te->handle, Rect{tx + sdx, ty + sdy, tw, th},
                                                Rect{0.0f, 0.0f, 1.0f, 1.0f}, scol, eff_alpha,
                                                eff_rot});
                                        }
                                    }
                                }
                            }
                            ui_quads.push_back(UiQuadItem{te->handle, Rect{tx, ty, tw, th},
                                                          Rect{0.0f, 0.0f, 1.0f, 1.0f},
                                                          main_txt_col, eff_alpha, eff_rot});
                            ++stats.ui_texts;
                        }
                    }
                }
            }
        }

        const auto children_snapshot = tr->children;
        if (active_layout) {
            std::vector<const NativeAssetObject*> layout_children;
            std::vector<const NativeAssetObject*> free_children;
            std::vector<Vec2> child_sizes;
            std::vector<Vec2> child_flex;
            for (const auto* ch_tr : children_snapshot) {
                if (!ch_tr || !ch_tr->owner_go || !ch_tr->owner_go->active_self ||
                    ch_tr->class_id != 224) {
                    continue;
                }
                const auto le = get_game_object_layout_element(ch_tr->owner_go);
                if (le.ignore_layout) {
                    free_children.push_back(ch_tr->owner_go);
                    continue;
                }
                layout_children.push_back(ch_tr->owner_go);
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
            for (const auto* fgo : free_children) {
                fn(fn, fgo, rect, eff_alpha, eff_interact, eff_blocks, nullptr, eff_rot, depth + 1,
                   dump_tree, next_inside_interactive, false, eff_sx, eff_sy);
            }
            for (size_t ci = 0; ci < layout_children.size(); ++ci) {
                fn(fn, layout_children[ci], rect, eff_alpha, eff_interact, eff_blocks, &solved[ci],
                   eff_rot, depth + 1, dump_tree, next_inside_interactive, false, eff_sx, eff_sy);
            }
        } else {
            for (const auto* ch_tr : children_snapshot) {
                if (ch_tr && ch_tr->owner_go) {
                    fn(fn, ch_tr->owner_go, rect, eff_alpha, eff_interact, eff_blocks, nullptr,
                       eff_rot, depth + 1, dump_tree, next_inside_interactive, false, eff_sx,
                       eff_sy);
                }
            }
        }

        if (push_scissor) {
            flush_ui_quads();
            scissor_stack.pop_back();
            backend.set_scissor_rect(scissor_stack.empty() ? nullptr : &scissor_stack.back());
        }
    };

    size_t next_world_mesh = 0;
    for (const auto& rc : root_canvases) {
        while (next_world_mesh < world_meshes.size()) {
            const auto& wm = world_meshes[next_world_mesh];
            bool before = false;
            if (std::fabs(wm.cam.depth - rc.cam_depth) > 1e-4f) {
                before = (wm.cam.depth < rc.cam_depth);
            } else if (wm.sorting_layer_id != rc.sorting_layer_id) {
                before = (wm.sorting_layer_id < rc.sorting_layer_id);
            } else if (wm.sort_order != rc.sorting_order) {
                before = (wm.sort_order < rc.sorting_order);
            }
            if (!before) break;
            flush_ui_quads();
            draw_world_mesh_to(wm, vw, vh);
            ++next_world_mesh;
        }
        ui_scale = compute_canvas_scale_factor(rc.go, vw, vh);
        canvas_ref_ppu = compute_canvas_ref_ppu(rc.go);
        pref_memo.clear();
        canvas_hits_start = out_ui_hits.size();
        walk_ui(walk_ui, rc.go, root_rect, rc.anc_alpha, rc.anc_interact, rc.anc_blocks,
                &root_rect, 0.0f, 0, /*dump_tree=*/false, false, true, ui_scale, ui_scale);
    }
    while (next_world_mesh < world_meshes.size()) {
        flush_ui_quads();
        draw_world_mesh_to(world_meshes[next_world_mesh], vw, vh);
        ++next_world_mesh;
    }
    if (!deferred_overlays.empty()) {
        std::stable_sort(deferred_overlays.begin(), deferred_overlays.end(),
                         [](const DeferredOverlayCanvas& a, const DeferredOverlayCanvas& b) {
                             return a.sorting_order < b.sorting_order;
                         });
        for (const auto& ov : deferred_overlays) {
            ui_scale = ov.scale_x;
            pref_memo.clear();
            canvas_hits_start = out_ui_hits.size();
            walk_ui(walk_ui, ov.go, ov.rect, ov.alpha, ov.interact, ov.blocks, &ov.rect, ov.rot,
                    1, /*dump_tree=*/false, false, true, ov.scale_x, ov.scale_y);
        }
    }
    flush_ui_quads();

    // Evict stale temporary RenderTexture GPU handles (e.g. per-frame GetTemporary blur RTs)
    // so GPU memory stays bounded across multi-second post-process transitions.
    if (cam_rt_gpu_.size() > 16u) {
        for (auto it = cam_rt_gpu_.begin(); it != cam_rt_gpu_.end();) {
            if (frame_idx - it->second.last_frame > 8) {
                if (it->second.handle != kNullTextureHandle) {
                    backend.destroy_texture(it->second.handle);
                }
                cam_rt_views_.erase(it->first);
                it = cam_rt_gpu_.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (diag.dump_diag_go && !diag.diag_go_name.empty()) {
        if (diag.diag_go_name == "*") {
            for (const auto& rc : root_canvases) {
                ui_scale = compute_canvas_scale_factor(rc.go, vw, vh);
                canvas_ref_ppu = compute_canvas_ref_ppu(rc.go);
                pref_memo.clear();
                walk_ui(walk_ui, rc.go, root_rect, rc.anc_alpha, rc.anc_interact, rc.anc_blocks,
                        &root_rect, 0.0f, 0, /*dump_tree=*/true, false, true, ui_scale, ui_scale);
            }
        } else if (const auto* target = bridge_.find_go_by_name(std::string(diag.diag_go_name))) {
            ui_scale = compute_canvas_scale_factor(target, vw, vh);
            canvas_ref_ppu = compute_canvas_ref_ppu(target);
            pref_memo.clear();
            walk_ui(walk_ui, target, root_rect, 1.0f, true, true, &root_rect, 0.0f, 0,
                    /*dump_tree=*/true, false, true, ui_scale, ui_scale);
        }
    }

    return stats;
}

bool PlayerFrameRenderer::render_camera_to_rt(RenderBackend& backend, proscenia_script_host_t*,
                                              const NativeAssetObject& cam,
                                              NativeAssetObject& target_rt, int frame_idx) {
    if (cam.class_id != 20 || target_rt.class_id != 84 || target_rt.rt_width <= 0 ||
        target_rt.rt_height <= 0) {
        return false;
    }
    const uint32_t rw = static_cast<uint32_t>(
        std::clamp<int32_t>(target_rt.rt_width, 1, static_cast<int32_t>(config_.max_rt_dim)));
    const uint32_t rh = static_cast<uint32_t>(
        std::clamp<int32_t>(target_rt.rt_height, 1, static_cast<int32_t>(config_.max_rt_dim)));
    const float vw = static_cast<float>(rw);
    const float vh = static_cast<float>(rh);
    const uint32_t mask = static_cast<uint32_t>(cam.cam_culling_mask);

    auto is_hierarchy_active = [](const NativeAssetObject* go) -> bool {
        for (int depth = 0; go && depth < 64; ++depth) {
            if (!go->active_self || go->is_prefab_template) return false;
            go = (go->transform && go->transform->parent) ? go->transform->parent->owner_go
                                                          : nullptr;
        }
        return true;
    };

    float cam_x = 0.0f, cam_y = 0.0f, dummy_z = 0.0f, dsx = 1.0f, dsy = 1.0f, drot = 0.0f;
    if (cam.owner_go) {
        compute_world_trs_2d(cam.owner_go, cam_x, cam_y, dummy_z, dsx, dsy, drot);
    }
    const float ortho_size =
        (cam.cam_ortho && cam.cam_ortho_size > 0.01f) ? cam.cam_ortho_size : 5.0f;

    struct RtMeshItem {
        const NativeAssetObject* mr = nullptr;
        const UnityObjectBridge::NativeMeshData* md = nullptr;
        const NativeAssetObject* tex = nullptr;
        const GpuTextureEntry* te = nullptr;
        Mat4d world{};
        float opacity = 1.0f;
        int32_t sort_order = 0;
        Color color{1.0f, 1.0f, 1.0f, 1.0f};
        Color multiply_color{1.0f, 1.0f, 1.0f, 1.0f};
        Color screen_color{0.0f, 0.0f, 0.0f, 0.0f};
        BlendMode blend = BlendMode::Alpha;
    };
    std::vector<RtMeshItem> meshes;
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
        const auto* tex = bridge_.get_renderer_texture(mr, "_MainTex");
        if (!tex || tex->class_id != 28) continue;
        const auto* mat = bridge_.get_renderer_material(mr);
        const std::string mlow = mat ? to_lower_ascii(mat->name_utf8) : "";
        if (mlow == "mask" || mlow.find("maskbuffer") != std::string::npos) continue;
        const float opacity = bridge_.get_renderer_float(mr, "_Opacity").value_or(1.0f);
        if (opacity <= 0.005f) continue;
        const auto* te = ensure_gpu_texture_obj(backend, tex, -1, frame_idx);
        if (!te) continue;
        BlendMode blend = BlendMode::Alpha;
        if (mlow.find("additive") != std::string::npos) blend = BlendMode::Additive;
        else if (mlow.find("multiply") != std::string::npos) blend = BlendMode::Multiply;
        else if (mlow.find("screen") != std::string::npos) blend = BlendMode::Screen;
        meshes.push_back(RtMeshItem{
            mr,
            md,
            tex,
            te,
            compute_world_mat4d(mr->owner_go),
            opacity,
            mr->sorting_order,
            bridge_.get_renderer_color(mr, "_Color").value_or(Color{1.0f, 1.0f, 1.0f, 1.0f}),
            bridge_.get_renderer_color(mr, "_MultiplyColor").value_or(Color{1.0f, 1.0f, 1.0f, 1.0f}),
            bridge_.get_renderer_color(mr, "_ScreenColor").value_or(Color{0.0f, 0.0f, 0.0f, 0.0f}),
            blend,
        });
    }
    std::stable_sort(meshes.begin(), meshes.end(),
                     [](const RtMeshItem& a, const RtMeshItem& b) {
                         if (a.mr->sorting_layer_id != b.mr->sorting_layer_id) {
                             return a.mr->sorting_layer_id < b.mr->sorting_layer_id;
                         }
                         if (a.sort_order != b.sort_order) {
                             return a.sort_order < b.sort_order;
                         }
                         const double az = a.world.wz();
                         const double bz = b.world.wz();
                         if (std::fabs(az - bz) > 1e-9) return az > bz;
                         return a.mr->instance_id < b.mr->instance_id;
                     });

    struct WorldSpriteItem {
        const NativeAssetObject* sr = nullptr;
        const GpuTextureEntry* te = nullptr;
        float wx = 0.0f, wy = 0.0f, wz = 0.0f;
        float sx = 1.0f, sy = 1.0f, rot = 0.0f;
    };
    std::vector<WorldSpriteItem> sprites;
    for (const auto& up : bridge_.objects()) {
        const auto* sr = up.get();
        if (!sr || sr->class_id != 212 || !sr->renderer_enabled || !sr->owner_go ||
            !is_hierarchy_active(sr->owner_go) || !sr->sr_sprite ||
            sr->sr_sprite->class_id != 213 || sr->sr_color.a <= 0.01f) {
            continue;
        }
        const uint32_t layer_bit = 1u << (static_cast<uint32_t>(sr->owner_go->layer) & 31u);
        if ((mask & layer_bit) == 0u) continue;
        const auto* sp = sr->sr_sprite;
        const auto* te = ensure_gpu_texture_obj(backend, sp->sprite_texture, -1, frame_idx);
        if (!te) {
            te = ensure_gpu_texture(backend, sp->sprite_tex_file_key, sp->sprite_tex_path_id, -1,
                                    frame_idx);
        }
        if (!te) continue;
        WorldSpriteItem item{};
        item.sr = sr;
        item.te = te;
        compute_world_trs_2d(sr->owner_go, item.wx, item.wy, item.wz, item.sx, item.sy, item.rot);
        sprites.push_back(item);
    }
    std::stable_sort(sprites.begin(), sprites.end(),
                     [](const WorldSpriteItem& a, const WorldSpriteItem& b) {
                         if (a.sr->sorting_layer_id != b.sr->sorting_layer_id) {
                             return a.sr->sorting_layer_id < b.sr->sorting_layer_id;
                         }
                         if (a.sr->sorting_order != b.sr->sorting_order) {
                             return a.sr->sorting_order < b.sr->sorting_order;
                         }
                         return a.wz > b.wz;
                     });

    // Draw only renderers matching this camera's cullingMask — never ScreenSpaceOverlay or
    // other-camera UI canvases (e.g. a Save menu canvas on a different camera).
    const Color clear_col =
        (cam.cam_clear_flags == 1 || cam.cam_clear_flags == 2) ? cam.cam_bg_color
                                                               : Color{0.0f, 0.0f, 0.0f, 1.0f};
    if (!backend.begin_offscreen_frame(rw, rh, clear_col)) {
        return false;
    }

    const float px_per_unit = vh / (2.0f * ortho_size);
    for (const auto& wm : meshes) {
        const size_t vc = wm.md->positions.size();
        const bool has_uv = (wm.md->uvs.size() >= vc);
        const bool has_col = (wm.md->colors.size() >= vc);
        mesh_verts_.resize(vc);
        for (size_t vi = 0; vi < vc; ++vi) {
            const auto& p = wm.md->positions[vi];
            double wx = 0.0, wy = 0.0, wz = 0.0;
            wm.world.transform_point(p.x, p.y, p.z, wx, wy, wz);
            const float sx = static_cast<float>(vw * 0.5 + (wx - cam_x) * px_per_unit);
            const float sy = static_cast<float>(vh * 0.5 - (wy - cam_y) * px_per_unit);
            const float u = has_uv ? wm.md->uvs[vi].x : 0.0f;
            const float v = has_uv ? (1.0f - wm.md->uvs[vi].y) : 0.0f;
            const Color vc_col = has_col ? wm.md->colors[vi] : Color{1.0f, 1.0f, 1.0f, 1.0f};
            mesh_verts_[vi] = Vertex2D{
                sx, sy, u, v,
                Color{wm.color.r * vc_col.r, wm.color.g * vc_col.g, wm.color.b * vc_col.b,
                      wm.color.a * vc_col.a * wm.opacity}};
        }
        Draw2DOptions opts{};
        opts.blend = wm.blend;
        opts.multiply_color = wm.multiply_color;
        opts.screen_color = wm.screen_color;
        opts.premultiplied_texture = false;
        backend.draw_indexed_triangles_ex(wm.te->handle, mesh_verts_, wm.md->indices, opts);
    }
    for (const auto& ws : sprites) {
        const auto* sp = ws.sr->sr_sprite;
        const float ppu = sp->sprite_pixels_to_units > 0.0f ? sp->sprite_pixels_to_units : 100.0f;
        const float sw_px = (sp->sprite_rect.width / ppu) * std::fabs(ws.sx) * px_per_unit;
        const float sh_px = (sp->sprite_rect.height / ppu) * std::fabs(ws.sy) * px_per_unit;
        const float cx = vw * 0.5f + (ws.wx - cam_x) * px_per_unit;
        const float cy = vh * 0.5f - (ws.wy - cam_y) * px_per_unit;
        const float qx = cx - sw_px * sp->sprite_pivot.x;
        const float qy = cy - sh_px * (1.0f - sp->sprite_pivot.y);
        Rect uv = sprite_rect_to_top_down_uv(sp->sprite_rect, ws.te->width, ws.te->height);
        if (ws.sr->sr_flip_x || ws.sx < 0.0f) {
            uv.x += uv.width;
            uv.width = -uv.width;
        }
        if (ws.sr->sr_flip_y || ws.sy < 0.0f) {
            uv.y += uv.height;
            uv.height = -uv.height;
        }
        backend.draw_quad(
            QuadDrawCmd{ws.te->handle, Rect{qx, qy, sw_px, sh_px}, uv, ws.sr->sr_color, ws.rot});
    }

    std::vector<uint8_t> rgba;
    if (!backend.end_offscreen_frame_readback(rgba)) {
        return false;
    }
    target_rt.runtime_rgba = std::move(rgba);
    target_rt.rt_width = static_cast<int32_t>(rw);
    target_rt.rt_height = static_cast<int32_t>(rh);
    target_rt.runtime_rgba_bottom_up = false;
    ++target_rt.runtime_tex_gen;
    return true;
}

} // namespace proscenia
