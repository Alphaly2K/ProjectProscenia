#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/core/math.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"
#include "proscenia/render/render_backend.hpp"
#include "proscenia/script_abi/proscenia_script_host.h"

namespace proscenia {

class AssetDatabase;
struct TmpSdfFont;
class UnityObjectBridge;
struct NativeAssetObject;

// Platform-independent frame rendering pipeline shared across player targets (macOS, Android,
// SDL3). Owns lazy GPU texture/RenderTexture/mask-RT/TMP-SDF/text caches and drives:
// - Background material / transition cross-fade
// - World-space 2D MeshRenderer pass (Live2D Cubism / Spine) with cached method lookup + R8 masks
// - Offscreen Camera.targetTexture passes
// - World-space 2D SpriteRenderer pass
// - UGUI Canvas pass (CanvasScaler, localScale, LayoutGroup, ContentSizeFitter incl. Image
//   preferred size, Mask/RectMask2D scissor, 9-slice/Filled Image, Text/TMP, hit-testing)

struct BoundTextureRequest {
    std::string file_key;
    int64_t path_id = 0;
    int32_t name_id = -1;
    const NativeAssetObject* mat_ptr = nullptr;
    int32_t w = 0;
    int32_t h = 0;
    std::string name;
    const NativeAssetObject* tex_ptr = nullptr;
};

struct GpuTextureEntry {
    TextureHandle handle = kNullTextureHandle;
    uint32_t width = 0;
    uint32_t height = 0;
    std::string name;
    int64_t last_frame = 0;
    size_t gpu_bytes = 0;
    bool evictable = false;
    int32_t unity_format = 0; // Unity TextureFormat enum (e.g. 3 = RGB24 opaque without alpha)
};

struct TextTextureEntry {
    TextureHandle handle = kNullTextureHandle;
    uint32_t width = 0;
    uint32_t height = 0;
    size_t byte_size = 0;
    int64_t last_frame = 0;
    bool has_alpha_tags = false;
};

struct TextRasterizerOps {
    // Returns true if the platform rasterizer has an embedded TTF/OTF registered for `norm_key`.
    std::function<bool(std::string_view norm_key)> has_embedded_font;
    // Measures UTF-8 text natural pixel bounds for layout preferred sizing.
    std::function<bool(std::string_view clean_utf8, float px_size, float max_w,
                       std::string_view font_name, Vec2& out_size)>
        measure;
    // Rasterizes UTF-8 text to straight-alpha white RGBA8 (RGB=255 even when alpha=0).
    std::function<bool(std::string_view clean_utf8, float px_size, uint32_t max_w, uint32_t max_h,
                       int32_t horiz_align, std::string_view font_name,
                       std::vector<uint8_t>& out_rgba, uint32_t& out_w, uint32_t& out_h)>
        rasterize;
    // Optional per-codepoint opacity variant (one 0..255 alpha entry per UTF-8 codepoint).
    std::function<bool(std::string_view clean_utf8, const std::vector<uint8_t>& char_alpha,
                       float px_size, uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                       std::string_view font_name, std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                       uint32_t& out_h)>
        rasterize_alpha;
    // Optional per-codepoint RGBA variant (4 bytes R,G,B,A per UTF-8 codepoint) for mixed
    // inline <color=...> + <alpha=#XX> rich text. Returns straight-alpha RGBA8.
    std::function<bool(std::string_view clean_utf8, const std::vector<uint8_t>& char_rgba,
                       float px_size, uint32_t max_w, uint32_t max_h, int32_t horiz_align,
                       std::string_view font_name, std::vector<uint8_t>& out_rgba, uint32_t& out_w,
                       uint32_t& out_h)>
        rasterize_rgba;
    // Optional styled variant supporting per-codepoint font size (px) alongside optional RGBA/alpha.
    std::function<bool(std::string_view clean_utf8, const std::vector<uint8_t>* char_alpha,
                       const std::vector<uint8_t>* char_rgba,
                       const std::vector<float>* char_size_px, float px_size, uint32_t max_w,
                       uint32_t max_h, int32_t horiz_align, std::string_view font_name,
                       std::vector<uint8_t>& out_rgba, uint32_t& out_w, uint32_t& out_h)>
        rasterize_styled;
};

struct PlayerRendererConfig {
    uint32_t max_texture_dim = 16384u;
    uint32_t max_rt_dim = 4096u;
    bool flip_rt_v = false;             // true for GLES bottom-up FBOs, false for Metal
    bool bg_cover_close_aspect = false; // cover scaling when BG aspect is close to target aspect
    int min_loading_ms = 0;
    bool log_texture_uploads = true;
    bool log_texture_failures = true;
    size_t gpu_texture_budget_bytes = 256u * 1024u * 1024u; // LRU cap for file-backed GPU textures
    size_t cam_rt_budget_bytes = 64u * 1024u * 1024u;       // Cap for idle Camera/DrawNow RTs
    size_t text_texture_budget_bytes = 32u * 1024u * 1024u; // LRU cap for rasterized text textures
    size_t max_text_textures = 256u;                        // Max cached text textures
    size_t max_alpha_text_textures = 16u;                   // Aggressive cap for typewriter <alpha> frames
};

struct PlayerFrameDiag {
    bool diag_ui = false;
    bool dump_diag_go = false;
    std::string_view diag_go_name;
};

struct PlayerFrameStats {
    size_t ui_quads = 0;
    size_t ui_nine_slices = 0;
    size_t ui_texts = 0;
    size_t ui_buttons = 0;
    size_t canvases = 0;
    size_t world_meshes = 0;
    size_t mask_groups = 0;
    size_t mesh_draws = 0;
    size_t sprite_draws = 0;
};

struct SceneLightInfo {
    Vec3 position{0.0f, 0.0f, 0.0f};
    Vec3 direction{0.0f, 0.0f, 1.0f};
    Color color{1.0f, 1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    float range = 10.0f;
    int32_t type = 2; // 0=Spot, 1=Directional, 2=Point
    float spot_angle_deg = 30.0f;
    float inner_spot_angle_deg = 21.80208f;
    int32_t culling_mask = -1;
};

// Summarizes a 1D/2D tone-curve LUT or tint swatch texture into an RGB multiplier for
// vertex-colored 2D/3D toned sprites (e.g. _ToneTex + _ToneIntensity shaders).
[[nodiscard]] Color compute_tone_lut_tint_from_rgba(std::span<const uint8_t> rgba, uint32_t w,
                                                    uint32_t h) noexcept;

// Blends `base` RGB toward `base * tone_rgb` by clamped `tone_intensity` in [0, 1].
[[nodiscard]] Color apply_tone_intensity(const Color& base, float tone_intensity,
                                         const Color& tone_rgb) noexcept;

// Approximates URP/Standard Lit shading at a 3D world vertex from active Light components.
// Returns (1,1,1,1) when no active light matches `layer_bit`.
[[nodiscard]] Color evaluate_persp_lit_shading(
    const Vec3& world_pos, const Vec3& world_normal, uint32_t layer_bit,
    const std::vector<SceneLightInfo>& lights,
    const Color& emission = Color{0.0f, 0.0f, 0.0f, 0.0f}) noexcept;

// Chooses barycentric subdivision factor N (producing N*N sub-triangles) for large 3D
// perspective triangles so painter's sort, affine UVs, and per-vertex lighting stay accurate.
[[nodiscard]] uint32_t compute_persp_subdiv_steps(double max_edge_len) noexcept;

// Computes GPU backing resolution for a live Camera.targetTexture, supersampling full-screen
// aspect-matched RTs up to the physical display RT resolution (capped at 2x and max_rt_dim)
// without changing logical RenderTexture dimensions seen by managed code.
void compute_supersampled_rt_size(int32_t logical_w, int32_t logical_h, uint32_t screen_rt_w,
                                  uint32_t screen_rt_h, uint32_t max_rt_dim, uint32_t& out_w,
                                  uint32_t& out_h) noexcept;

// Computes GPU backing resolution for an offscreen TemporaryRenderTexture (e.g. Naninovel
// LayeredActorBehaviour 1500x3000 or 3328x3541 composites), preserving exact aspect ratio while
// capping oversized offscreen targets to the display resolution so unused super-resolution pixels
// never bloat GPU VRAM.
void compute_capped_temp_rt_size(int32_t logical_w, int32_t logical_h, uint32_t screen_rt_w,
                                 uint32_t screen_rt_h, uint32_t max_rt_dim, uint32_t& out_w,
                                 uint32_t& out_h) noexcept;

class PlayerFrameRenderer {
public:
    PlayerFrameRenderer(AssetDatabase& assets, UnityObjectBridge& bridge,
                        PlayerRendererConfig config = {}, TextRasterizerOps text_ops = {});
    ~PlayerFrameRenderer();

    PlayerFrameRenderer(const PlayerFrameRenderer&) = delete;
    PlayerFrameRenderer& operator=(const PlayerFrameRenderer&) = delete;

    void set_config(const PlayerRendererConfig& config) noexcept { config_ = config; }
    [[nodiscard]] const PlayerRendererConfig& config() const noexcept { return config_; }
    void set_text_ops(TextRasterizerOps ops) { text_ops_ = std::move(ops); }

    void enqueue_texture(BoundTextureRequest req);
    void upload_queued_textures(RenderBackend& backend, int frame_idx);

    const GpuTextureEntry* ensure_gpu_texture(RenderBackend& backend, const std::string& file_key,
                                              int64_t path_id, int32_t name_id, int frame_idx);
    const GpuTextureEntry* ensure_gpu_texture_obj(RenderBackend& backend,
                                                  const NativeAssetObject* tex_nat, int32_t name_id,
                                                  int frame_idx);

    Vec2 measure_text(const std::string& raw_text, float px_size, float max_w,
                      const NativeAssetObject* font_nat = nullptr);
    const TextTextureEntry* get_or_create_text_tex(RenderBackend& backend,
                                                   const std::string& raw_text, float px_size,
                                                   uint32_t max_w, uint32_t max_h,
                                                   int32_t horiz_align,
                                                   const NativeAssetObject* font_nat = nullptr,
                                                   const Color* base_rgb = nullptr,
                                                   bool* out_baked_rgb = nullptr,
                                                   Color* out_uniform_rgb = nullptr,
                                                   float base_font_size = 0.0f);

    // Executes one full scene + UI frame. `on_begin_scene_pass` (optional) runs after R8 mask
    // pre-pass and Camera.targetTexture offscreen passes finish, before drawing BG/world/UI
    // (used by Android GLES to bind its game-resolution FBO).
    PlayerFrameStats render_frame(RenderBackend& backend, proscenia_script_host_t* host, float vw,
                                  float vh, uint32_t rt_w, uint32_t rt_h, int frame_idx,
                                  int64_t total_ms, std::vector<UiHitEntry>& out_ui_hits,
                                  const PlayerFrameDiag& diag = {},
                                  const std::function<void()>& on_begin_scene_pass = {});

    // Renders what `cam` sees (culled by `cam.cam_culling_mask`, including 3D perspective
    // geometry and ScreenSpaceCamera/WorldSpace UI canvases bound to `cam`) into `target_rt`
    // via RenderBackend's isolated offscreen pass. Never draws ScreenSpaceOverlay or
    // other-camera UI canvases.
    [[nodiscard]] bool render_camera_to_rt(RenderBackend& backend, proscenia_script_host_t* host,
                                           const NativeAssetObject& cam,
                                           NativeAssetObject& target_rt, int frame_idx);

    void clear_cubism_caches();
    void destroy_gpu_resources(RenderBackend& backend);

    // Explicit lifecycle eviction hooks (wired from Object.Destroy / RenderTexture.Release* /
    // Resources.UnloadAsset / AssetBundle.Unload).
    void evict_texture(RenderBackend& backend, const NativeAssetObject* obj);
    size_t evict_textures_for_file(RenderBackend& backend, const std::string& file_key);

    [[nodiscard]] uint64_t tex_uploaded_count() const noexcept { return tex_uploaded_; }
    [[nodiscard]] const std::string& active_bg_key() const noexcept { return active_bg_key_; }
    [[nodiscard]] size_t bg_material_count() const noexcept { return bg_materials_.size(); }
    [[nodiscard]] size_t cached_texture_count() const noexcept { return gpu_textures_.size(); }
    [[nodiscard]] size_t gpu_texture_bytes() const noexcept { return gpu_tex_bytes_; }
    [[nodiscard]] size_t cached_cam_rt_count() const noexcept { return cam_rt_gpu_.size(); }
    [[nodiscard]] size_t cam_rt_bytes() const noexcept { return cam_rt_bytes_; }
    [[nodiscard]] size_t cached_text_texture_count() const noexcept { return text_textures_.size(); }
    [[nodiscard]] size_t text_texture_bytes() const noexcept { return text_tex_bytes_; }
    void dump_memory_stats() const;

private:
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

    struct CamRtEntry {
        TextureHandle handle = kNullTextureHandle;
        uint32_t width = 0;
        uint32_t height = 0;
        int64_t last_frame = 0;
        int64_t last_sampled_frame = -1;
        size_t gpu_bytes = 0;
    };

    struct CubismMethodCache {
        bool probed = false;
        proscenia_vm_method_t get_mesh = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_main_tex = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_opacity = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_color = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_mult_color = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_screen_color = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_sorting_order = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_blend_add = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_blend_mult = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_is_inverted = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t get_masks = PROSCENIA_VM_HANDLE_NULL;
    };

    struct CubismDrawStaticCache {
        int32_t blend = -1; // -1 unset, 1 additive, 2 multiply
        bool invert_mask = false;
        std::vector<const NativeAssetObject*> masks;
    };

    struct PreUiMaskRequest {
        const NativeAssetObject* go = nullptr;
        std::vector<Vertex2D> verts;
        std::vector<uint32_t> indices;
    };

    void render_ui_canvases(
        RenderBackend& backend, proscenia_script_host_t* host, float vw, float vh, uint32_t rt_w,
        uint32_t rt_h, int frame_idx, const std::vector<RootCanvasItem>& root_canvases,
        const std::function<void(const RootCanvasItem*)>& draw_world_before_canvas,
        std::vector<UiHitEntry>* out_ui_hits, PlayerFrameStats& stats, const PlayerFrameDiag& diag,
        uint32_t cull_mask = ~0u,
        const std::unordered_map<const NativeAssetObject*, TextureHandle>* pre_ui_masks = nullptr,
        bool allow_inline_mask_rt = true, bool use_hw_scissor = true,
        std::vector<PreUiMaskRequest>* collect_masks_only = nullptr,
        const NativeAssetObject* dump_only_go = nullptr);

    [[nodiscard]] bool render_camera_to_rt_impl(RenderBackend& backend,
                                                proscenia_script_host_t* host,
                                                const NativeAssetObject& cam,
                                                NativeAssetObject& target_rt, int frame_idx,
                                                int recursion_depth, bool prefer_gpu_rt);

    const SpriteTrimPadding* lookup_sprite_trim_padding(const NativeAssetObject* sp);
    Color resolve_tone_lut_tint(const NativeAssetObject* tone_tex);
    const TmpSdfFont* get_tmp_sdf_font(const NativeAssetObject* font_nat);
    const CubismMethodCache& lookup_cubism_methods(proscenia_script_host_t* host,
                                                   proscenia_vm_class_t ccls);
    void evict_gpu_textures_if_needed(RenderBackend& backend, int64_t frame_idx);
    void evict_cam_rts_if_needed(RenderBackend& backend, int64_t frame_idx);
    void evict_text_textures_if_needed(RenderBackend& backend, const std::string* pinned_key = nullptr);

    AssetDatabase& assets_;
    UnityObjectBridge& bridge_;
    PlayerRendererConfig config_{};
    TextRasterizerOps text_ops_{};

    std::vector<BoundTextureRequest> tex_queue_;
    std::unordered_map<std::string, GpuTextureEntry> gpu_textures_;
    std::unordered_map<std::string, uint64_t> runtime_tex_gens_;
    std::unordered_set<std::string> failed_textures_;
    std::unordered_map<const NativeAssetObject*, CamRtEntry> cam_rt_gpu_;
    std::unordered_map<const NativeAssetObject*, GpuTextureEntry> cam_rt_views_;
    std::unordered_map<const NativeAssetObject*, std::vector<const NativeAssetObject*>>
        rt_blit_sources_;
    std::vector<TextureHandle> mask_rt_pool_;
    std::vector<std::pair<uint32_t, uint32_t>> mask_rt_sizes_;
    std::vector<TextureHandle> thumb_mask_rt_pool_;
    std::vector<std::pair<uint32_t, uint32_t>> thumb_mask_rt_sizes_;
    TextureHandle sprite_mask_rt_ = kNullTextureHandle;
    uint32_t sprite_mask_rt_w_ = 0u;
    uint32_t sprite_mask_rt_h_ = 0u;
    TextureHandle ui_mask_rt_ = kNullTextureHandle;
    uint32_t ui_mask_rt_w_ = 0u;
    uint32_t ui_mask_rt_h_ = 0u;
    std::unordered_map<std::string, std::unique_ptr<TmpSdfFont>> sdf_fonts_;
    std::unordered_map<std::string, TextTextureEntry> text_textures_;
    std::unordered_map<std::string, Vec2> text_size_cache_;
    std::unordered_map<proscenia_vm_class_t, CubismMethodCache> cubism_mcache_;
    std::unordered_map<const NativeAssetObject*, CubismDrawStaticCache> cubism_dcache_;
    std::unordered_map<const NativeAssetObject*, SpriteTrimPadding> sprite_trim_cache_;
    std::unordered_map<std::string, SpriteAtlasAsset> sprite_atlas_cache_;
    std::unordered_map<std::string, Color> tone_lut_tint_cache_;

    std::string active_bg_key_;
    std::string active_bg_file_key_;
    int64_t active_bg_path_id_ = 0;
    const NativeAssetObject* active_bg_tex_ptr_ = nullptr;
    std::vector<const NativeAssetObject*> bg_materials_;
    int64_t loading_hold_until_ms_ = 0;
    int64_t current_frame_idx_ = 0;
    uint32_t last_rt_w_ = 0u;
    uint32_t last_rt_h_ = 0u;
    uint64_t tex_uploaded_ = 0;
    size_t gpu_tex_bytes_ = 0;
    size_t cam_rt_bytes_ = 0;
    size_t text_tex_bytes_ = 0;
    size_t alpha_text_tex_count_ = 0;
    std::vector<Vertex2D> mesh_verts_;
};

} // namespace proscenia
