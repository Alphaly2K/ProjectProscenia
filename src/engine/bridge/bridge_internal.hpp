#pragma once

#include "proscenia/engine/unity_object_bridge.hpp"

#include "proscenia/assets/binary_reader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace proscenia {

float compute_canvas_scale_factor(const NativeAssetObject* canvas_go, float vw, float vh) noexcept;
float compute_canvas_ref_ppu(const NativeAssetObject* canvas_go) noexcept;

struct IcallBindingList {
    struct Entry {
        const char* sig;
        proscenia_icall_fn fn;
    };
    std::vector<Entry> entries;

    void add(const char* sig, proscenia_icall_fn fn) { entries.push_back({sig, fn}); }
};

namespace bridge_detail {

// Public Unity 6000.x blittable interop struct layouts:
struct ManagedSpanWrapper {
    const void* begin = nullptr;
    int32_t length = 0;
};

struct BlittableArrayWrapper {
    void* data = nullptr;
    int32_t size = 0;
    int32_t update_flags = 0;
};

struct RectOffsetData {
    int32_t left = 0;
    int32_t right = 0;
    int32_t top = 0;
    int32_t bottom = 0;
};

struct NativeAnimCurve {
    struct Key {
        float time = 0.0f;
        float value = 0.0f;
        float in_tan = 0.0f;
        float out_tan = 0.0f;
        int32_t tangent_mode = 0;
        int32_t weighted_mode = 0;
        float in_weight = 0.0f;
        float out_weight = 0.0f;
    };
    std::vector<Key> keys;
    int32_t pre_wrap = 0;
    int32_t post_wrap = 0;
    int32_t rotation_order = 4;
};

bool is_scene_file_key(std::string_view key);
bool is_go_hierarchy_active(const NativeAssetObject* go);
void mark_hierarchy_prefab(NativeAssetObject* node, bool is_template);
void mark_hierarchy_prefab(NativeAssetObject* node, bool is_template,
                           std::unordered_set<NativeAssetObject*>& visited);
void append_codepoint_utf8(std::string& out, uint32_t cp);
std::string uwr_read_span_or_str(const proscenia_value_t& v);
std::optional<std::string> uwr_decode_url_path(std::string_view url);
void* uwr_extract_ptr(proscenia_script_host_t* h, const proscenia_value_t& v);
std::string ab_lower_ascii(std::string_view s);
proscenia_script_status_t ab_make_str_array(proscenia_script_host_t* h,
                                            const std::vector<std::string>& strs,
                                            proscenia_value_t* out_res,
                                            proscenia_error_buf_t* out_err);
std::string read_managed_string_utf8(proscenia_script_host_t* host, proscenia_vm_object_t str_obj,
                                     size_t max_chars = 512u);
float wrap_curve_time(float t, float t0, float t1, int32_t mode);
float eval_anim_curve(const NativeAnimCurve& c, float t);
bool read_animation_curve_binary(BinaryReader& r, NativeAnimCurve& out,
                                        std::string& stop_reason);
bool populate_managed_anim_curve(proscenia_script_host_t* host, proscenia_vm_object_t obj,
                                        NativeAnimCurve&& parsed);
uint32_t unity_string_to_hash(std::string_view s);
uint32_t unity_crc32(std::string_view s);
std::string to_lower_ascii(std::string_view s);
void* extract_native_ptr(proscenia_script_host_t* h, const proscenia_value_t& v);
std::string utf16_to_utf8_basic_str(const std::u16string& s);
proscenia_script_status_t return_managed_u16_str(proscenia_script_host_t* h,
                                                 const std::u16string& s16,
                                                 proscenia_value_t* out_res,
                                                 proscenia_error_buf_t* out_err);
std::u16string utf8_to_utf16_basic(std::string_view s);
bool populate_json_object(std::string_view src, proscenia_script_host_t* host,
                          proscenia_vm_object_t target, proscenia_error_buf_t* out_err);

// Immediate-mode draw commands recorded from UnityEngine.Graphics.DrawMesh and
// UnityEngine.Graphics.DrawMeshNow (into an active RenderTexture via GL state).
struct ImmediateMeshDraw {
    const NativeAssetObject* mesh = nullptr;
    const NativeAssetObject* material = nullptr;
    const NativeAssetObject* camera = nullptr;
    const NativeAssetObject* main_tex = nullptr;
    const NativeAssetObject* trans_tex = nullptr;
    float trans_progress = 0.0f;
    Color tint{1.0f, 1.0f, 1.0f, 1.0f};
    float opacity = 1.0f;
    float matrix[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; // column-major
    int32_t layer = 0;
    int32_t submesh = 0;
    std::string mat_name;
    std::vector<Vec3> positions;
    std::vector<Vec2> uvs;
    std::vector<Color> colors;
    std::vector<uint32_t> indices;
};

struct RtDrawNowCmd {
    const NativeAssetObject* main_tex = nullptr;
    Color tint{1.0f, 1.0f, 1.0f, 1.0f};
    float opacity = 1.0f;
    float blur_radius_px = 0.0f;
    uint8_t blur_axis = 0u; // 0 = horizontal 1D, 1 = vertical 1D, 2 = isotropic 2D
    std::string mat_name;
    // Combined clip-space transform (proj * view * model) in column-major order.
    float mvp[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::vector<Vec3> positions;
    std::vector<Vec2> uvs;
    std::vector<Color> colors;
    std::vector<uint32_t> indices;
};

struct RtDrawNowBatch {
    Color clear_color{0.0f, 0.0f, 0.0f, 0.0f};
    bool clear = true;
    std::vector<RtDrawNowCmd> cmds;
};

std::vector<ImmediateMeshDraw> drain_immediate_mesh_draws(const UnityObjectBridge* bridge);
void collect_dirty_rt_draw_batches(
    const UnityObjectBridge* bridge,
    std::vector<std::pair<const NativeAssetObject*, RtDrawNowBatch>>& out);

// Shared stateless icall callbacks referenced across multiple domains.
proscenia_script_status_t app_get_is_editor(void*, proscenia_script_host_t*, uint32_t,
                                            const proscenia_value_t*, proscenia_value_t* out_res,
                                            proscenia_error_buf_t*);
proscenia_script_status_t cam_zero_i32(void*, proscenia_script_host_t*, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*);
proscenia_script_status_t canvas_null_ptr(void*, proscenia_script_host_t*, uint32_t,
                                          const proscenia_value_t*, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*);
proscenia_script_status_t null_obj(void*, proscenia_script_host_t*, uint32_t,
                                   const proscenia_value_t*, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*);
proscenia_script_status_t null_ptr(void*, proscenia_script_host_t*, uint32_t,
                                   const proscenia_value_t*, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*);
proscenia_script_status_t one_f32(void*, proscenia_script_host_t*, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*);
proscenia_script_status_t rt_false(void*, proscenia_script_host_t*, uint32_t,
                                   const proscenia_value_t*, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*);
proscenia_script_status_t rt_true(void*, proscenia_script_host_t*, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*);
proscenia_script_status_t shader_zero_f32(void*, proscenia_script_host_t*, uint32_t,
                                          const proscenia_value_t*, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*);
proscenia_script_status_t tr_noop(void*, proscenia_script_host_t*, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t*,
                                  proscenia_error_buf_t*);
proscenia_script_status_t zero_i32(void*, proscenia_script_host_t*, uint32_t,
                                   const proscenia_value_t*, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*);
proscenia_script_status_t zero_i64(void*, proscenia_script_host_t*, uint32_t,
                                   const proscenia_value_t*, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*);
proscenia_script_status_t zero_u64(void*, proscenia_script_host_t*, uint32_t,
                                   const proscenia_value_t*, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*);

// Shared lifecycle helper called by both bridge_runtime and bridge_icalls_core.
void wake_go_subtree_on_activate(proscenia_script_host_t* host, NativeAssetObject* go_nat,
                                 int depth = 0);
void disable_go_subtree_on_deactivate(proscenia_script_host_t* host, NativeAssetObject* go_nat,
                                      int depth = 0);

} // namespace bridge_detail

struct UnityObjectBridge::RectTransformHelper {
    // Returns true if `tr` owns an enabled Screen Space Canvas (Overlay or Camera) with no
    // enclosing ancestor Canvas. In Unity, root Screen Space Canvases drive their RectTransform
    // to logical viewport size and pivot (0.5, 0.5) even when nested under a plain Transform
    // container (e.g. Naninovel<Runtime>/TextPrinter/NormalPrinter) and even if the prefab
    // serialized m_Pivot = (0, 0).
    static bool is_root_screen_canvas(const NativeAssetObject* tr) noexcept {
        if (!tr || !tr->owner_go) return false;
        bool has_screen_canvas = false;
        for (const auto* c : tr->owner_go->components) {
            if (c && c->class_id == 223 && c->enabled && c->canvas_render_mode != 2) {
                has_screen_canvas = true;
                break;
            }
        }
        if (!has_screen_canvas) return false;
        for (const auto* p = tr->parent; p; p = p->parent) {
            if (!p->owner_go) continue;
            for (const auto* c : p->owner_go->components) {
                if (c && c->class_id == 223 && c->enabled) {
                    return false;
                }
            }
        }
        return true;
    }

    static Vec2 calc_size(const UnityObjectBridge* self, const NativeAssetObject* tr,
                          int depth = 0) {
        if (!self || !tr || depth > 24) {
            return Vec2{self ? static_cast<float>(self->screen_width_) : 1280.0f,
                        self ? static_cast<float>(self->screen_height_) : 720.0f};
        }
        if (is_root_screen_canvas(tr)) {
            float rw = static_cast<float>(self->screen_width_);
            float rh = static_cast<float>(self->screen_height_);
            // Reuse player renderer's canvas scale factor so root Canvases without a
            // standard CanvasScaler (e.g. UguiLetterBoxCanvasScaler) report logical
            // canvas coordinates matching rendering instead of raw physical pixels.
            const float sc = compute_canvas_scale_factor(tr->owner_go, rw, rh);
            if (sc > 0.01f) {
                rw /= sc;
                rh /= sc;
            }
            return Vec2{rw, rh};
        }
        const Vec2 p = tr->parent ? calc_size(self, tr->parent, depth + 1)
                                  : Vec2{static_cast<float>(self->screen_width_),
                                         static_cast<float>(self->screen_height_)};
        const float w = (tr->anchor_max.x - tr->anchor_min.x) * p.x + tr->size_delta.x;
        const float h = (tr->anchor_max.y - tr->anchor_min.y) * p.y + tr->size_delta.y;
        return Vec2{std::max(0.0f, w), std::max(0.0f, h)};
    }

    // Anchor reference offset in parent local space (Unity Y-up, origin at parent pivot).
    static Vec2 calc_anchor_ref(const UnityObjectBridge* self, const NativeAssetObject* tr) {
        if (!self || !tr || tr->class_id != 224 || !tr->parent ||
            tr->parent->class_id != 224) {
            return Vec2{0.0f, 0.0f};
        }
        const Vec2 psz = calc_size(self, tr->parent, 0);
        const Vec2 pp =
            is_root_screen_canvas(tr->parent) ? Vec2{0.5f, 0.5f} : tr->parent->pivot;
        return Vec2{
            (tr->anchor_min.x + (tr->anchor_max.x - tr->anchor_min.x) * tr->pivot.x - pp.x) *
                psz.x,
            (tr->anchor_min.y + (tr->anchor_max.y - tr->anchor_min.y) * tr->pivot.y - pp.y) *
                psz.y,
        };
    }

    // Walks from the RectTransform root to node accumulating scaled (anchorRef + anchoredPosition)
    // in Unity Y-up space centered at the root pivot.
    static void calc_world_pivot(const UnityObjectBridge* self, const NativeAssetObject* node,
                                 Vec2& out_pos, Vec2& out_scale) {
        const NativeAssetObject* chain[32]{};
        int n = 0;
        for (const auto* cur = node; cur && cur->class_id == 224 && n < 32; cur = cur->parent) {
            chain[n++] = cur;
        }
        Vec2 pos{0.0f, 0.0f};
        Vec2 scale{1.0f, 1.0f};
        for (int i = n - 1; i >= 0; --i) {
            const auto* cur = chain[i];
            if (cur->parent && cur->parent->class_id == 224) {
                const Vec2 aref = calc_anchor_ref(self, cur);
                pos.x += (aref.x + cur->anchored_position.x) * scale.x;
                pos.y += (aref.y + cur->anchored_position.y) * scale.y;
            }
            scale.x *= cur->local_scale.x;
            scale.y *= cur->local_scale.y;
        }
        out_pos = pos;
        out_scale = scale;
    }
};

} // namespace proscenia
