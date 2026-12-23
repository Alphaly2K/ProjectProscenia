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
    static Vec2 calc_size(const UnityObjectBridge* self, const NativeAssetObject* tr,
                          int depth = 0) {
        if (!self || !tr || depth > 24) {
            return Vec2{self ? static_cast<float>(self->screen_width_) : 1280.0f,
                        self ? static_cast<float>(self->screen_height_) : 720.0f};
        }
        bool is_root_canvas = false;
        if (tr->owner_go) {
            for (const auto* c : tr->owner_go->components) {
                if (c && c->class_id == 223 && c->enabled) {
                    is_root_canvas = true;
                    break;
                }
            }
        }
        if (is_root_canvas && !tr->parent) {
            float rw = static_cast<float>(self->screen_width_);
            float rh = static_cast<float>(self->screen_height_);
            for (const auto* c : tr->owner_go->components) {
                if (c && c->class_id == 114 && c->enabled && c->canvas_scale_mode == 1 &&
                    c->canvas_ref_resolution.x > 1.0f && c->canvas_ref_resolution.y > 1.0f) {
                    const float lw = std::log2(rw / c->canvas_ref_resolution.x);
                    const float lh = std::log2(rh / c->canvas_ref_resolution.y);
                    const float sc = std::pow(2.0f, lw * (1.0f - c->canvas_match_wh) +
                                                        lh * c->canvas_match_wh);
                    if (sc > 0.01f) {
                        rw /= sc;
                        rh /= sc;
                    }
                    break;
                }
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
        const Vec2 pp = tr->parent->pivot;
        return Vec2{
            (tr->anchor_min.x + (tr->anchor_max.x - tr->anchor_min.x) * tr->pivot.x - pp.x) *
                psz.x,
            (tr->anchor_min.y + (tr->anchor_max.y - tr->anchor_min.y) * tr->pivot.y - pp.y) *
                psz.y,
        };
    }
};

} // namespace proscenia
