#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge_internal.hpp"

#include "proscenia/assets/asset_bundle.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/core/log.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace proscenia {

using namespace bridge_detail;

void UnityObjectBridge::append_icalls_ui(IcallBindingList& out) {
    auto rt_point_in_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !out_res || argc < 2) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec2 sp{};
        if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::memcpy(&sp, argv[0].as.ptr, sizeof(Vec2));
        } else if (argv[0].kind == PROSCENIA_VAL_VEC2) {
            sp = Vec2{argv[0].as.v2.x, argv[0].as.v2.y};
        } else {
            return PROSCENIA_SCRIPT_OK;
        }
        const NativeAssetObject* rt = self->find_native(extract_native_ptr(h, argv[1]));
        if (!rt || rt->class_id != 224) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec4 offset{};
        if (argc >= 4) {
            if (argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
                std::memcpy(&offset, argv[3].as.ptr, sizeof(Vec4));
            } else if (argv[3].kind == PROSCENIA_VAL_VEC4) {
                offset = Vec4{argv[3].as.v4.x, argv[3].as.v4.y, argv[3].as.v4.z, argv[3].as.v4.w};
            }
        }
        const float sw = static_cast<float>(self->screen_width_ > 0 ? self->screen_width_ : 1280);
        const float sh = static_cast<float>(self->screen_height_ > 0 ? self->screen_height_ : 720);
        // Fast path: match against the exact screen-space rect rendered & clipped this frame
        // (honors LayoutGroup, ContentSizeFitter, localScale, CanvasScaler, and Mask/RectMask2D).
        if (self->ui_layout_gen() > 0u && rt->rt_last_screen_rect_gen == self->ui_layout_gen()) {
            const float gy = sh - sp.y;
            const Rect& r = rt->rt_last_screen_rect;
            const float sc = (rt->rt_last_ui_scale > 1e-4f) ? rt->rt_last_ui_scale : 1.0f;
            const float min_x = r.x + offset.x * sc;
            const float max_x = r.x + r.width - offset.z * sc;
            const float min_y = r.y + offset.w * sc;
            const float max_y = r.y + r.height - offset.y * sc;
            const Rect& clip = rt->rt_last_clipped_rect;
            const bool in_clip = (sp.x >= clip.x && sp.x <= clip.x + clip.width &&
                                  gy >= clip.y && gy <= clip.y + clip.height);
            out_res->as.b = (in_clip && sp.x >= min_x && sp.x <= max_x && gy >= min_y &&
                             gy <= max_y)
                                ? 1
                                : 0;
            return PROSCENIA_SCRIPT_OK;
        }
        // Inactive or disabled-ancestor-Canvas RectTransforms must never accept raycast hits.
        for (const NativeAssetObject* cur = rt; cur; cur = cur->parent) {
            if (cur->owner_go) {
                if (!cur->owner_go->active_self) {
                    return PROSCENIA_SCRIPT_OK;
                }
                for (const auto* c : cur->owner_go->components) {
                    if (c && c->class_id == 223 && !c->enabled) {
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
            }
        }
        std::vector<const NativeAssetObject*> chain;
        for (const NativeAssetObject* cur = rt; cur && chain.size() < 32; cur = cur->parent) {
            if (cur->class_id != 224) break;
            chain.push_back(cur);
            bool has_canvas = false;
            if (cur->owner_go) {
                for (const auto* c : cur->owner_go->components) {
                    if (c && c->class_id == 223) {
                        has_canvas = true;
                        break;
                    }
                }
            }
            if (has_canvas && (!cur->parent || cur->parent->class_id != 224)) break;
        }
        const NativeAssetObject* root = chain.back();
        const Vec2 root_sz = RectTransformHelper::calc_size(self, root, 0);
        const float sx = (root_sz.x > 1e-3f) ? (sw / root_sz.x) : 1.0f;
        const float sy = (root_sz.y > 1e-3f) ? (sh / root_sz.y) : 1.0f;
        // Root Screen Space Canvases always use effective pivot (0.5, 0.5) matching
        // RectTransformHelper::calc_anchor_ref and Unity's driven root Canvas RectTransform.
        const Vec2 root_pivot =
            RectTransformHelper::is_root_screen_canvas(root) ? Vec2{0.5f, 0.5f} : root->pivot;
        // Origin at bottom-left of screen in canvas-logical units.
        Vec2 pivot_pos{root_sz.x * root_pivot.x, root_sz.y * root_pivot.y};
        float acc_sx = 1.0f, acc_sy = 1.0f;
        for (size_t i = chain.size() - 1; i > 0; --i) {
            const NativeAssetObject* ch = chain[i - 1];
            const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, ch);
            pivot_pos.x += (aref.x + ch->anchored_position.x) * acc_sx;
            pivot_pos.y += (aref.y + ch->anchored_position.y) * acc_sy;
            acc_sx *= std::fabs(ch->local_scale.x);
            acc_sy *= std::fabs(ch->local_scale.y);
        }
        const Vec2 sz = RectTransformHelper::calc_size(self, rt, 0);
        const float min_x = (pivot_pos.x - sz.x * rt->pivot.x * acc_sx + offset.x) * sx;
        const float min_y = (pivot_pos.y - sz.y * rt->pivot.y * acc_sy + offset.y) * sy;
        const float max_x = (pivot_pos.x + sz.x * (1.0f - rt->pivot.x) * acc_sx - offset.z) * sx;
        const float max_y = (pivot_pos.y + sz.y * (1.0f - rt->pivot.y) * acc_sy - offset.w) * sy;
        out_res->as.b = (sp.x >= min_x && sp.x <= max_x && sp.y >= min_y && sp.y <= max_y) ? 1 : 0;
        return PROSCENIA_SCRIPT_OK;
    };
    struct CanvasIcallHelper {
        static NativeAssetObject* extract_nat(UnityObjectBridge* self, proscenia_script_host_t* h,
                                              const proscenia_value_t& v) {
            if (!self) return nullptr;
            void* p = (v.kind == PROSCENIA_VAL_PTR) ? v.as.ptr : nullptr;
            if (!p && v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &p);
            }
            return p ? self->find_native_mut(p) : nullptr;
        }
        // Per Unity public docs: nested Canvas without overrideSorting inherits sortingOrder and
        // sortingLayerID from the nearest ancestor Canvas that has overrideSorting or is root.
        static const NativeAssetObject* effective_sorting_canvas(const NativeAssetObject* nat) {
            if (!nat) return nullptr;
            if (nat->canvas_override_sorting) return nat;
            const auto* go = (nat->class_id == 1) ? nat : nat->owner_go;
            const auto* cur = (go && go->transform) ? go->transform->parent : nullptr;
            const NativeAssetObject* best = nat;
            for (int depth = 0; cur && depth < 64; ++depth) {
                if (cur->owner_go) {
                    for (const auto* c : cur->owner_go->components) {
                        if (c && c->class_id == 223) {
                            best = c;
                            if (c->canvas_override_sorting) return c;
                            break;
                        }
                    }
                }
                cur = cur->parent;
            }
            return best;
        }
        static const NativeAssetObject* find_root_canvas(UnityObjectBridge* self,
                                                         proscenia_script_host_t* h,
                                                         uint32_t argc,
                                                         const proscenia_value_t* argv) {
            if (!self || argc < 1) return nullptr;
            const auto* nat = extract_nat(self, h, argv[0]);
            if (!nat) return nullptr;
            const NativeAssetObject* root = nat;
            const auto* go = (nat->class_id == 1) ? nat : nat->owner_go;
            const auto* cur = (go && go->transform) ? go->transform->parent : nullptr;
            for (int depth = 0; cur && depth < 64; ++depth) {
                if (cur->owner_go) {
                    for (const auto* c : cur->owner_go->components) {
                        if (c && c->class_id == 223) {
                            root = c;
                            break;
                        }
                    }
                }
                cur = cur->parent;
            }
            return root;
        }
    };
    auto canvas_get_sorting_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t ord = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                if (const auto* eff = CanvasIcallHelper::effective_sorting_canvas(nat)) {
                    ord = eff->canvas_sorting_order;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = ord;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_sorting_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                nat->canvas_sorting_order = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_sorting_layer_id = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t lid = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                if (const auto* eff = CanvasIcallHelper::effective_sorting_canvas(nat)) {
                    lid = eff->canvas_sorting_layer_id;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = lid;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_sorting_layer_id = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t*,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                nat->canvas_sorting_layer_id = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_sorting_layer_name_str =
        [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t* out_res, proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        std::u16string name = u"Default";
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                if (!nat->canvas_sorting_layer_name_utf16.empty()) {
                    name = nat->canvas_sorting_layer_name_utf16;
                }
            }
        }
        return return_managed_u16_str(h, name, out_res, out_err);
    };
    auto canvas_get_sorting_layer_name_injected =
        [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
        if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
            span->begin = nat->canvas_sorting_layer_name_utf16.data();
            span->length = static_cast<int32_t>(nat->canvas_sorting_layer_name_utf16.size());
        } else {
            static const std::u16string kDefault = u"Default";
            span->begin = kDefault.data();
            span->length = static_cast<int32_t>(kDefault.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_sorting_layer_name =
        [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0]);
        if (!nat) return PROSCENIA_SCRIPT_OK;
        if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
            nat->canvas_sorting_layer_name_utf16 = utf8_to_utf16_basic(
                std::string_view(argv[1].as.utf8.data, argv[1].as.utf8.length));
        } else if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                nat->canvas_sorting_layer_name_utf16.assign(
                    u16, u16 + static_cast<size_t>(span->length));
            } else {
                nat->canvas_sorting_layer_name_utf16 = u"Default";
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_additional_shader_channels = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                                    const proscenia_value_t* argv,
                                                    proscenia_value_t* out_res,
                                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t ch = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                ch = nat->canvas_additional_shader_channels;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = ch;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_additional_shader_channels = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                                    const proscenia_value_t* argv, proscenia_value_t*,
                                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                nat->canvas_additional_shader_channels = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_override_sorting = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t ov = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                ov = nat->canvas_override_sorting ? 1u : 0u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ov;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_override_sorting = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t*,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                const bool val = (argv[1].kind == PROSCENIA_VAL_BOOL)
                                     ? (argv[1].as.b != 0)
                                     : (argv[1].as.i32 != 0);
                nat->canvas_override_sorting = val;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_is_root = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t is_root = 1;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0]);
            const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
            const auto* cur = (go && go->transform) ? go->transform->parent : nullptr;
            for (int depth = 0; cur && depth < 64; ++depth) {
                if (cur->owner_go) {
                    for (const auto* c : cur->owner_go->components) {
                        if (c && c->class_id == 223) {
                            is_root = 0;
                            break;
                        }
                    }
                    if (!is_root) break;
                }
                cur = cur->parent;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = is_root;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_root_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->resolve_handle || !out_res) return PROSCENIA_SCRIPT_OK;
        const auto* root = CanvasIcallHelper::find_root_canvas(self, h, argc, argv);
        if (root && root->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, root->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_root = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->get_gc_handle_intptr || !out_res) return PROSCENIA_SCRIPT_OK;
        const auto* root = CanvasIcallHelper::find_root_canvas(self, h, argc, argv);
        if (root && root->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, root->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_create = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new RectOffsetData{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_destroy = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                delete static_cast<RectOffsetData*>(p);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_l = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = (argc >= 1) ? uwr_extract_ptr(h, argv[0]) : nullptr;
        const int32_t v = p ? static_cast<const RectOffsetData*>(p)->left : 0;
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_set_l = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                static_cast<RectOffsetData*>(p)->left = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_r = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = (argc >= 1) ? uwr_extract_ptr(h, argv[0]) : nullptr;
        const int32_t v = p ? static_cast<const RectOffsetData*>(p)->right : 0;
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_set_r = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                static_cast<RectOffsetData*>(p)->right = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_t = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = (argc >= 1) ? uwr_extract_ptr(h, argv[0]) : nullptr;
        const int32_t v = p ? static_cast<const RectOffsetData*>(p)->top : 0;
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_set_t = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                static_cast<RectOffsetData*>(p)->top = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_b = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = (argc >= 1) ? uwr_extract_ptr(h, argv[0]) : nullptr;
        const int32_t v = p ? static_cast<const RectOffsetData*>(p)->bottom : 0;
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_set_b = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                static_cast<RectOffsetData*>(p)->bottom = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_h = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t v = 0;
        if (argc >= 1) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                const auto* ro = static_cast<const RectOffsetData*>(p);
                v = ro->left + ro->right;
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_get_v = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t v = 0;
        if (argc >= 1) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                const auto* ro = static_cast<const RectOffsetData*>(p);
                v = ro->top + ro->bottom;
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = v; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rect_offset_add_rem = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr &&
            argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memcpy(argv[2].as.ptr, argv[1].as.ptr, sizeof(float) * 4u);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct GUIStyleData {
        std::u16string raw_name;
        int32_t font_size = 12;
        int32_t alignment = 0;
        RectOffsetData rect_offsets[4]{};
        uint64_t style_states[8]{};
    };
    auto guistyle_create = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new GUIStyleData{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_destroy = [](void*, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete static_cast<GUIStyleData*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_get_name = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
            if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* st = static_cast<const GUIStyleData*>(argv[0].as.ptr);
                span->begin = st->raw_name.data();
                span->length = static_cast<int32_t>(st->raw_name.size());
            } else {
                span->begin = nullptr;
                span->length = 0;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_set_name = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* st = static_cast<GUIStyleData*>(argv[0].as.ptr);
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                st->raw_name.assign(u16, u16 + static_cast<size_t>(span->length));
            } else {
                st->raw_name.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_get_ro_ptr = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = nullptr;
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* st = static_cast<GUIStyleData*>(argv[0].as.ptr);
            const int32_t idx = (argv[1].as.i32 >= 0 && argv[1].as.i32 < 4) ? argv[1].as.i32 : 0;
            p = &st->rect_offsets[idx];
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = p; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistyle_get_ss_ptr = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = nullptr;
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* st = static_cast<GUIStyleData*>(argv[0].as.ptr);
            const int32_t idx = (argv[1].as.i32 >= 0 && argv[1].as.i32 < 8) ? argv[1].as.i32 : 0;
            p = &st->style_states[idx];
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = p; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistylestate_init = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new uint64_t[4]{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto guistylestate_cleanup = [](void*, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete[] static_cast<uint64_t*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto event_internal_create = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                    proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = new uint64_t[16]{};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto event_internal_destroy = [](void*, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            delete[] static_cast<uint64_t*>(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Color col{1.0f, 1.0f, 1.0f, 1.0f};
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                col = nat->cr_color;
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &col, sizeof(col));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC4;
            out_res->as.v4 = {col.r, col.g, col.b, col.a};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_set_color = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            Color col{};
            bool ok = false;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(&col, argv[1].as.ptr, sizeof(Color));
                ok = true;
            } else if (argv[1].kind == PROSCENIA_VAL_VEC4) {
                col = Color{argv[1].as.v4.x, argv[1].as.v4.y, argv[1].as.v4.z, argv[1].as.v4.w};
                ok = true;
            }
            if (ok) {
                if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                    nat->cr_color = col;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_set_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_F32) {
                    nat->cr_alpha = std::clamp(argv[1].as.f32, 0.0f, 1.0f);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        float a = 1.0f;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                a = nat->cr_alpha;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = a;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_set_cull = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                nat->cr_cull = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_cull = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t c = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                c = nat->cr_cull ? 1u : 0u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = c;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_set_cull_transparent_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t*,
                                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 2) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (auto* nat = self->find_native_mut(cached)) {
                nat->cr_cull_transparent_mesh = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_cull_transparent_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t c = 1;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (const auto* nat = self->find_native(cached)) {
                c = nat->cr_cull_transparent_mesh ? 1u : 0u;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = c;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_one_f32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = 1.0f; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_scale_factor = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const float sw = static_cast<float>((self && self->screen_width_ > 0) ? self->screen_width_ : 1280);
        const float sh = static_cast<float>((self && self->screen_height_ > 0) ? self->screen_height_ : 720);
        const NativeAssetObject* root_go = nullptr;
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                root_go = (nat->class_id == 1) ? nat : nat->owner_go;
                const auto* cur = (root_go && root_go->transform) ? root_go->transform->parent
                                                                  : nullptr;
                for (int depth = 0; cur && depth < 64; ++depth) {
                    if (cur->owner_go) {
                        for (const auto* c : cur->owner_go->components) {
                            if (c && c->class_id == 223 && c->enabled) {
                                root_go = cur->owner_go;
                                break;
                            }
                        }
                    }
                    cur = cur->parent;
                }
            }
        }
        const float sf = compute_canvas_scale_factor(root_go, sw, sh);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = sf;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_ref_ppu = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        float ppu = 100.0f;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                ppu = nat->canvas_ref_ppu_set ? nat->canvas_ref_pixels_per_unit
                                              : compute_canvas_ref_ppu(nat->owner_go);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = ppu > 0.0f ? ppu : 100.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_ref_ppu = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_F32 && argv[1].as.f32 > 0.0f) {
            if (auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                nat->canvas_ref_pixels_per_unit = argv[1].as.f32;
                nat->canvas_ref_ppu_set = true;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_display_size = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const float sz[2]{static_cast<float>(self ? self->screen_width_ : 1280),
                              static_cast<float>(self ? self->screen_height_ : 720)};
            std::memcpy(argv[1].as.ptr, sz, sizeof(sz));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_pixel_rect = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const Rect r{0.0f, 0.0f, static_cast<float>(self ? self->screen_width_ : 1280),
                         static_cast<float>(self ? self->screen_height_ : 720)};
            std::memcpy(argv[1].as.ptr, &r, sizeof(r));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_default_mat = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                 const proscenia_value_t*, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && h->vtable->create_object && out_res) {
            const auto cls_mat =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Material");
            if (cls_mat != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_mat, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    (void)self->attach_native(h, obj, 21, "DefaultCanvasMaterial");
                    out_res->as.obj = obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_world_camera_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (self && h && argc >= 1 && out_res && h->vtable->resolve_handle) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            const auto* cam = n ? n->canvas_world_camera : nullptr;
            if (cam && cam->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, cam->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_world_camera = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (self && h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && out_res) {
            const auto* n = self->find_native(argv[0].as.ptr);
            const auto* cam = n ? n->canvas_world_camera : nullptr;
            if (cam && cam->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, cam->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_world_camera = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                void* cam_ptr = extract_native_ptr(h, argv[1]);
                n->canvas_world_camera = cam_ptr ? self->find_native_mut(cam_ptr) : nullptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_render_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? n->canvas_render_mode : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_set_render_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->canvas_render_mode = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_set_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const float prev = n->canvas_alpha;
                n->canvas_alpha = argv[1].as.f32;
                n->canvas_alpha_touched = true;
                static const bool trace_ui = (std::getenv("PROSCENIA_TRACE_UI") != nullptr);
                if (trace_ui && ((prev <= 0.01f && n->canvas_alpha > 0.01f) ||
                                 (prev > 0.01f && n->canvas_alpha <= 0.01f))) {
                    std::fprintf(stderr, "[TRACE-CG] go=\"%s\" alpha %.2f -> %.2f\n",
                                 n->owner_go ? n->owner_go->name_utf8.c_str() : n->name_utf8.c_str(),
                                 prev, n->canvas_alpha);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_get_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = n ? n->canvas_alpha : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_set_interact = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const bool next = (argv[1].as.b != 0);
                if (n->canvas_interactable != next) {
                    n->canvas_interactable = next;
                    if (n->owner_go && !n->is_prefab_template) {
                        self->notify_canvas_group_changed(h, n->owner_go);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_get_interact = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!n || n->canvas_interactable) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_set_blocks = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->canvas_blocks_raycasts = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cg_get_blocks = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!n || n->canvas_blocks_raycasts) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto dummy_handle_ptr = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        static uint8_t kDummyNativeObj[16] = {};
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = kDummyNativeObj;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    auto cr_set_mesh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 2) {
            if (auto* n = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                // Unity UGUI Graphics reuse a single shared Graphic.workerMesh across every
                // CanvasRenderer.SetMesh call, so snapshot vertex/index data by value here.
                const auto* mesh_nat = CanvasIcallHelper::extract_nat(self, h, argv[1]);
                const auto* md = mesh_nat ? self->get_mesh_data(mesh_nat) : nullptr;
                if (md && !md->positions.empty() && md->indices.size() >= 3u) {
                    n->cr_mesh_positions = md->positions;
                    n->cr_mesh_indices = md->indices;
                } else {
                    n->cr_mesh_positions.clear();
                    n->cr_mesh_indices.clear();
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_clear = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                       const proscenia_value_t* argv, proscenia_value_t*,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1) {
            if (auto* n = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                n->cr_mesh_positions.clear();
                n->cr_mesh_indices.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_abs_depth = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t d = -1;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                d = nat->cr_absolute_depth;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = d;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cr_get_rel_depth = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t d = -1;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                d = nat->cr_relative_depth;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = d;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto canvas_get_render_order = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t ord = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (const auto* nat = CanvasIcallHelper::extract_nat(self, h, argv[0])) {
                if (nat->canvas_render_order >= 0) {
                    ord = nat->canvas_render_order;
                } else if (const auto* eff = CanvasIcallHelper::effective_sorting_canvas(nat)) {
                    ord = eff->canvas_sorting_order;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = ord;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    const struct { const char* sig; proscenia_icall_fn fn; } bindings[] = {
        {"UnityEngine.CanvasRenderer::set_hasPopInstruction", tr_noop},
        {"UnityEngine.CanvasRenderer::set_hasPopInstruction_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::get_hasPopInstruction", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_hasPopInstruction_Injected", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_absoluteDepth", cr_get_abs_depth},
        {"UnityEngine.CanvasRenderer::get_absoluteDepth_Injected", cr_get_abs_depth},
        {"UnityEngine.CanvasRenderer::set_cull", cr_set_cull},
        {"UnityEngine.CanvasRenderer::set_cull_Injected", cr_set_cull},
        {"UnityEngine.CanvasRenderer::get_cull", cr_get_cull},
        {"UnityEngine.CanvasRenderer::get_cull_Injected", cr_get_cull},
        {"UnityEngine.CanvasRenderer::set_cullTransparentMesh", cr_set_cull_transparent_mesh},
        {"UnityEngine.CanvasRenderer::set_cullTransparentMesh_Injected",
         cr_set_cull_transparent_mesh},
        {"UnityEngine.CanvasRenderer::get_cullTransparentMesh", cr_get_cull_transparent_mesh},
        {"UnityEngine.CanvasRenderer::get_cullTransparentMesh_Injected",
         cr_get_cull_transparent_mesh},
        {"UnityEngine.CanvasRenderer::Clear", cr_clear},
        {"UnityEngine.CanvasRenderer::Clear_Injected", cr_clear},
        {"UnityEngine.CanvasRenderer::SetAlpha", cr_set_alpha},
        {"UnityEngine.CanvasRenderer::SetAlpha_Injected", cr_set_alpha},
        {"UnityEngine.CanvasRenderer::GetAlpha", cr_get_alpha},
        {"UnityEngine.CanvasRenderer::GetAlpha_Injected", cr_get_alpha},
        {"UnityEngine.CanvasRenderer::SetColor", cr_set_color},
        {"UnityEngine.CanvasRenderer::SetColor_Injected", cr_set_color},
        {"UnityEngine.CanvasRenderer::GetColor", cr_get_color},
        {"UnityEngine.CanvasRenderer::GetColor_Injected", cr_get_color},
        {"UnityEngine.CanvasRenderer::SetMaterial", tr_noop},
        {"UnityEngine.CanvasRenderer::SetMaterial_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SetTexture", tr_noop},
        {"UnityEngine.CanvasRenderer::SetTexture_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SetAlphaTexture", tr_noop},
        {"UnityEngine.CanvasRenderer::SetAlphaTexture_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SetMesh", cr_set_mesh},
        {"UnityEngine.CanvasRenderer::SetMesh_Injected", cr_set_mesh},
        {"UnityEngine.CanvasRenderer::EnableRectClipping", tr_noop},
        {"UnityEngine.CanvasRenderer::EnableRectClipping_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::DisableRectClipping", tr_noop},
        {"UnityEngine.CanvasRenderer::DisableRectClipping_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::set_clippingSoftness", tr_noop},
        {"UnityEngine.CanvasRenderer::set_clippingSoftness_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::get_clippingSoftness", tr_noop},
        {"UnityEngine.CanvasRenderer::get_clippingSoftness_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SplitIndicesStreamsInternal", tr_noop},
        {"UnityEngine.CanvasRenderer::SplitUIVertexStreamsInternal", tr_noop},
        {"UnityEngine.CanvasRenderer::CreateUIVertexStreamInternal", tr_noop},
        {"UnityEngine.CanvasRenderer::get_hasRectClipping", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_hasRectClipping_Injected", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_hasMoved", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_hasMoved_Injected", app_get_is_editor},
        {"UnityEngine.CanvasRenderer::get_relativeDepth", cr_get_rel_depth},
        {"UnityEngine.CanvasRenderer::get_relativeDepth_Injected", cr_get_rel_depth},
        {"UnityEngine.CanvasRenderer::get_materialCount", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::get_materialCount_Injected", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::set_materialCount", tr_noop},
        {"UnityEngine.CanvasRenderer::set_materialCount_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::GetMaterial", canvas_null_ptr},
        {"UnityEngine.CanvasRenderer::GetMaterial_Injected", canvas_null_ptr},
        {"UnityEngine.CanvasRenderer::get_popMaterialCount", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::get_popMaterialCount_Injected", cam_zero_i32},
        {"UnityEngine.CanvasRenderer::set_popMaterialCount", tr_noop},
        {"UnityEngine.CanvasRenderer::set_popMaterialCount_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::SetPopMaterial", tr_noop},
        {"UnityEngine.CanvasRenderer::SetPopMaterial_Injected", tr_noop},
        {"UnityEngine.CanvasRenderer::GetPopMaterial", canvas_null_ptr},
        {"UnityEngine.CanvasRenderer::GetPopMaterial_Injected", canvas_null_ptr},
        {"UnityEngine.CanvasRenderer::SetMaterial", tr_noop},
        {"UnityEngine.Canvas::get_targetDisplay", cam_zero_i32},
        {"UnityEngine.Canvas::get_targetDisplay_Injected", cam_zero_i32},
        {"UnityEngine.Canvas::get_worldCamera", canvas_get_world_camera_obj},
        {"UnityEngine.Canvas::get_worldCamera_Injected", canvas_get_world_camera},
        {"UnityEngine.Canvas::set_worldCamera", canvas_set_world_camera},
        {"UnityEngine.Canvas::set_worldCamera_Injected", canvas_set_world_camera},
        {"UnityEngine.Canvas::get_renderMode", canvas_get_render_mode},
        {"UnityEngine.Canvas::get_renderMode_Injected", canvas_get_render_mode},
        {"UnityEngine.Canvas::set_renderMode", canvas_set_render_mode},
        {"UnityEngine.Canvas::set_renderMode_Injected", canvas_set_render_mode},
        {"UnityEngine.Canvas::get_sortingOrder", canvas_get_sorting_order},
        {"UnityEngine.Canvas::get_sortingOrder_Injected", canvas_get_sorting_order},
        {"UnityEngine.Canvas::get_renderOrder", canvas_get_render_order},
        {"UnityEngine.Canvas::get_renderOrder_Injected", canvas_get_render_order},
        {"UnityEngine.Canvas::set_sortingOrder", canvas_set_sorting_order},
        {"UnityEngine.Canvas::set_sortingOrder_Injected", canvas_set_sorting_order},
        {"UnityEngine.Canvas::get_sortingLayerID", canvas_get_sorting_layer_id},
        {"UnityEngine.Canvas::get_sortingLayerID_Injected", canvas_get_sorting_layer_id},
        {"UnityEngine.Canvas::set_sortingLayerID", canvas_set_sorting_layer_id},
        {"UnityEngine.Canvas::set_sortingLayerID_Injected", canvas_set_sorting_layer_id},
        {"UnityEngine.Canvas::get_sortingLayerName", canvas_get_sorting_layer_name_str},
        {"UnityEngine.Canvas::get_sortingLayerName_Injected",
         canvas_get_sorting_layer_name_injected},
        {"UnityEngine.Canvas::set_sortingLayerName", canvas_set_sorting_layer_name},
        {"UnityEngine.Canvas::set_sortingLayerName_Injected", canvas_set_sorting_layer_name},
        {"UnityEngine.Canvas::get_additionalShaderChannels", canvas_get_additional_shader_channels},
        {"UnityEngine.Canvas::get_additionalShaderChannels_Injected",
         canvas_get_additional_shader_channels},
        {"UnityEngine.Canvas::set_additionalShaderChannels", canvas_set_additional_shader_channels},
        {"UnityEngine.Canvas::set_additionalShaderChannels_Injected",
         canvas_set_additional_shader_channels},
        {"UnityEngine.Canvas::get_targetDisplay", cam_zero_i32},
        {"UnityEngine.Canvas::get_targetDisplay_Injected", cam_zero_i32},
        {"UnityEngine.Canvas::get_overrideSorting", canvas_get_override_sorting},
        {"UnityEngine.Canvas::get_overrideSorting_Injected", canvas_get_override_sorting},
        {"UnityEngine.Canvas::set_overrideSorting", canvas_set_override_sorting},
        {"UnityEngine.Canvas::set_overrideSorting_Injected", canvas_set_override_sorting},
        {"UnityEngine.Canvas::get_pixelPerfect", app_get_is_editor},
        {"UnityEngine.Canvas::get_pixelPerfect_Injected", app_get_is_editor},
        {"UnityEngine.Canvas::set_pixelPerfect", tr_noop},
        {"UnityEngine.Canvas::set_pixelPerfect_Injected", tr_noop},
        {"UnityEngine.Canvas::get_planeDistance", canvas_one_f32},
        {"UnityEngine.Canvas::get_planeDistance_Injected", canvas_one_f32},
        {"UnityEngine.Canvas::set_planeDistance", tr_noop},
        {"UnityEngine.Canvas::set_planeDistance_Injected", tr_noop},
        {"UnityEngine.Canvas::get_scaleFactor", canvas_get_scale_factor},
        {"UnityEngine.Canvas::get_scaleFactor_Injected", canvas_get_scale_factor},
        {"UnityEngine.Canvas::set_scaleFactor", tr_noop},
        {"UnityEngine.Canvas::set_scaleFactor_Injected", tr_noop},
        {"UnityEngine.Canvas::get_referencePixelsPerUnit", canvas_get_ref_ppu},
        {"UnityEngine.Canvas::get_referencePixelsPerUnit_Injected", canvas_get_ref_ppu},
        {"UnityEngine.Canvas::set_referencePixelsPerUnit", canvas_set_ref_ppu},
        {"UnityEngine.Canvas::set_referencePixelsPerUnit_Injected", canvas_set_ref_ppu},
        {"UnityEngine.Canvas::get_isRootCanvas", canvas_get_is_root},
        {"UnityEngine.Canvas::get_isRootCanvas_Injected", canvas_get_is_root},
        {"UnityEngine.Canvas::get_rootCanvas", canvas_get_root_obj},
        {"UnityEngine.Canvas::get_rootCanvas_Injected", canvas_get_root},
        {"UnityEngine.Canvas::get_renderingDisplaySize_Injected", canvas_display_size},
        {"UnityEngine.Canvas::get_pixelRect", canvas_pixel_rect},
        {"UnityEngine.Canvas::get_pixelRect_Injected", canvas_pixel_rect},
        {"UnityEngine.Canvas::GetDefaultCanvasMaterial", canvas_default_mat},
        {"UnityEngine.Canvas::GetDefaultCanvasMaterial_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_PTR;
                 out_res->as.ptr = nullptr;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && h && h->vtable->create_object && h->vtable->get_gc_handle_intptr &&
                 out_res) {
                 const auto cls_mat =
                     self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Material");
                 if (cls_mat != PROSCENIA_VM_HANDLE_NULL) {
                     proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                     if (h->vtable->create_object(h, cls_mat, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                         obj != PROSCENIA_VM_HANDLE_NULL) {
                         if (auto* nat = self->attach_native(h, obj, 21, "DefaultCanvasMaterial");
                             nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                             void* gc_ptr = nullptr;
                             if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) ==
                                 PROSCENIA_SCRIPT_OK) {
                                 out_res->as.ptr = gc_ptr;
                             }
                         }
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Canvas::GetDefaultCanvasTextMaterial_Injected", canvas_null_ptr},
        {"UnityEngine.Canvas::GetETC1SupportedCanvasMaterial", canvas_default_mat},
        {"UnityEngine.Canvas::GetETC1SupportedCanvasMaterial_Injected", canvas_null_ptr},
        {"UnityEngine.Canvas::ForceUpdateCanvases",
         [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (auto* self = static_cast<UnityObjectBridge*>(ud)) {
                 self->invoke_canvas_will_render(h);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.CanvasGroup::get_alpha", cg_get_alpha},
        {"UnityEngine.CanvasGroup::get_alpha_Injected", cg_get_alpha},
        {"UnityEngine.CanvasGroup::set_alpha", cg_set_alpha},
        {"UnityEngine.CanvasGroup::set_alpha_Injected", cg_set_alpha},
        {"UnityEngine.CanvasGroup::get_interactable", cg_get_interact},
        {"UnityEngine.CanvasGroup::get_interactable_Injected", cg_get_interact},
        {"UnityEngine.CanvasGroup::set_interactable", cg_set_interact},
        {"UnityEngine.CanvasGroup::set_interactable_Injected", cg_set_interact},
        {"UnityEngine.CanvasGroup::get_blocksRaycasts", cg_get_blocks},
        {"UnityEngine.CanvasGroup::get_blocksRaycasts_Injected", cg_get_blocks},
        {"UnityEngine.CanvasGroup::set_blocksRaycasts", cg_set_blocks},
        {"UnityEngine.CanvasGroup::set_blocksRaycasts_Injected", cg_set_blocks},
        {"UnityEngine.CanvasGroup::get_ignoreParentGroups", app_get_is_editor},
        {"UnityEngine.CanvasGroup::get_ignoreParentGroups_Injected", app_get_is_editor},
        {"UnityEngine.CanvasGroup::set_ignoreParentGroups", tr_noop},
        {"UnityEngine.CanvasGroup::set_ignoreParentGroups_Injected", tr_noop},
        {"UnityEngine.RectTransformUtility::PointInRectangle", rt_point_in_rect},
        {"UnityEngine.RectTransformUtility::PointInRectangle_Injected", rt_point_in_rect},
        {"UnityEngine.RectOffset::InternalCreate", rect_offset_create},
        {"UnityEngine.RectOffset::InternalDestroy", rect_offset_destroy},
        {"UnityEngine.RectOffset::get_left", rect_offset_get_l},
        {"UnityEngine.RectOffset::get_left_Injected", rect_offset_get_l},
        {"UnityEngine.RectOffset::set_left", rect_offset_set_l},
        {"UnityEngine.RectOffset::set_left_Injected", rect_offset_set_l},
        {"UnityEngine.RectOffset::get_right", rect_offset_get_r},
        {"UnityEngine.RectOffset::get_right_Injected", rect_offset_get_r},
        {"UnityEngine.RectOffset::set_right", rect_offset_set_r},
        {"UnityEngine.RectOffset::set_right_Injected", rect_offset_set_r},
        {"UnityEngine.RectOffset::get_top", rect_offset_get_t},
        {"UnityEngine.RectOffset::get_top_Injected", rect_offset_get_t},
        {"UnityEngine.RectOffset::set_top", rect_offset_set_t},
        {"UnityEngine.RectOffset::set_top_Injected", rect_offset_set_t},
        {"UnityEngine.RectOffset::get_bottom", rect_offset_get_b},
        {"UnityEngine.RectOffset::get_bottom_Injected", rect_offset_get_b},
        {"UnityEngine.RectOffset::set_bottom", rect_offset_set_b},
        {"UnityEngine.RectOffset::set_bottom_Injected", rect_offset_set_b},
        {"UnityEngine.RectOffset::get_horizontal", rect_offset_get_h},
        {"UnityEngine.RectOffset::get_horizontal_Injected", rect_offset_get_h},
        {"UnityEngine.RectOffset::get_vertical", rect_offset_get_v},
        {"UnityEngine.RectOffset::get_vertical_Injected", rect_offset_get_v},
        {"UnityEngine.RectOffset::Add_Injected", rect_offset_add_rem},
        {"UnityEngine.RectOffset::Remove_Injected", rect_offset_add_rem},
        {"UnityEngine.Event::Internal_Create", event_internal_create},
        {"UnityEngine.Event::Internal_Destroy", event_internal_destroy},
        {"UnityEngine.Event::CopyFromPtr_Injected", tr_noop},
        {"UnityEngine.Event::get_type_Injected", cam_zero_i32},
        {"UnityEngine.Event::GetEventCount", cam_zero_i32},
        {"UnityEngine.Event::PopEvent_Injected", app_get_is_editor},
        {"UnityEngine.Event::Internal_Use", tr_noop},
        {"UnityEngine.GUIStyle::Internal_Create", guistyle_create},
        {"UnityEngine.GUIStyle::Internal_Destroy", guistyle_destroy},
        {"UnityEngine.GUIStyle::Internal_Copy_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_rawName_Injected", guistyle_get_name},
        {"UnityEngine.GUIStyle::set_rawName_Injected", guistyle_set_name},
        {"UnityEngine.GUIStyle::get_fontSize_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_fontSize_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_alignment_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_alignment_Injected", tr_noop},
        {"UnityEngine.GUIStyle::set_wordWrap_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_wordWrap_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::set_richText_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_richText_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::set_contentOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_contentOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::set_clipOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_clipOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::set_Internal_clipOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_Internal_clipOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::set_fixedWidth_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_fixedWidth_Injected", shader_zero_f32},
        {"UnityEngine.GUIStyle::set_fixedHeight_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_fixedHeight_Injected", shader_zero_f32},
        {"UnityEngine.GUIStyle::set_stretchWidth_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_stretchWidth_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::set_stretchHeight_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_stretchHeight_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::set_clipping_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_clipping_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_imagePosition_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_imagePosition_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_fontStyle_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_fontStyle_Injected", cam_zero_i32},
        {"UnityEngine.GUIStyle::set_font_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_font_Injected", canvas_null_ptr},
        {"UnityEngine.GUIStyle::set_isGizmo_Injected", tr_noop},
        {"UnityEngine.GUIStyle::get_isGizmo_Injected", app_get_is_editor},
        {"UnityEngine.GUIStyle::Internal_GetCursorFlashOffset", shader_zero_f32},
        {"UnityEngine.GUIStyle::Internal_CalcSizeWithConstraints_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_CalcMinMaxWidth_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_GetTextRectOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::SetDefaultFont_Injected", tr_noop},
        {"UnityEngine.GUIStyle::GetDefaultFont_Injected", canvas_null_ptr},
        {"UnityEngine.GUIStyle::GetStyleStatePtr_Injected", guistyle_get_ss_ptr},
        {"UnityEngine.GUIStyle::AssignStyleState_Injected", tr_noop},
        {"UnityEngine.GUIStyle::GetRectOffsetPtr_Injected", guistyle_get_ro_ptr},
        {"UnityEngine.GUIStyle::AssignRectOffset_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_Draw_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_Draw2_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_CalcSize_Injected", tr_noop},
        {"UnityEngine.GUIStyle::Internal_CalcHeight_Injected", shader_zero_f32},
        {"UnityEngine.GUIStyleState::Init", guistylestate_init},
        {"UnityEngine.GUIStyleState::Cleanup", guistylestate_cleanup},
        {"UnityEngine.GUIStyleState::set_textColor_Injected", tr_noop},
        {"UnityEngine.GUIStyleState::get_textColor_Injected", tr_noop},
        {"UnityEngine.GUIStyleState::set_background_Injected", tr_noop},
        {"UnityEngine.GUIStyleState::get_background_Injected", canvas_null_ptr},
        {"UnityEngine.TextGenerator::Internal_Create", dummy_handle_ptr},
        {"UnityEngine.TextGenerator::Internal_Destroy", tr_noop},
        {"UnityEngine.TextGenerator::get_vertexCount", cam_zero_i32},
        {"UnityEngine.TextGenerator::get_characterCount", cam_zero_i32},
        {"UnityEngine.TextGenerator::get_lineCount", cam_zero_i32},
        {"UnityEngine.TextGenerator::get_fontSizeUsedForBestFit", cam_zero_i32},
        {"UnityEngine.TextGenerator::GetVerticesArray", canvas_null_ptr},
        {"UnityEngine.TextGenerator::GetCharactersArray", canvas_null_ptr},
        {"UnityEngine.TextGenerator::GetLinesArray", canvas_null_ptr},
        {"UnityEngine.TextGenerator::GetVerticesInternal",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
             // Unity 2018.2's Text.OnPopulateMesh indexes cachedTextGenerator.verts[0] before
             // checking (verts.Count - 4 <= 0). Ensure an empty List<UIVertex> holds 4 zeroed
             // vertices so verts[0] never throws ArgumentOutOfRangeException while emitting 0 quads.
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || !h->vtable || !h->vtable->get_object_class ||
                 !h->vtable->find_method || !h->vtable->invoke_method ||
                 !h->vtable->create_object || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
                 argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL) {
                 return PROSCENIA_SCRIPT_OK;
             }
             const proscenia_vm_object_t list_obj = argv[1].as.obj;
             proscenia_vm_class_t list_cls = PROSCENIA_VM_HANDLE_NULL;
             if (h->vtable->get_object_class(h, list_obj, &list_cls) != PROSCENIA_SCRIPT_OK ||
                 list_cls == PROSCENIA_VM_HANDLE_NULL) {
                 return PROSCENIA_SCRIPT_OK;
             }
             proscenia_vm_method_t get_count_m = PROSCENIA_VM_HANDLE_NULL;
             if (h->vtable->find_method(h, list_cls, "get_Count", 0u, &get_count_m) !=
                     PROSCENIA_SCRIPT_OK ||
                 get_count_m == PROSCENIA_VM_HANDLE_NULL) {
                 return PROSCENIA_SCRIPT_OK;
             }
             proscenia_value_t cnt_res{};
             if (h->vtable->invoke_method(h, get_count_m, list_obj, 0u, nullptr, &cnt_res,
                                          out_err) != PROSCENIA_SCRIPT_OK ||
                 cnt_res.kind != PROSCENIA_VAL_I32 || cnt_res.as.i32 > 0) {
                 return PROSCENIA_SCRIPT_OK;
             }
             proscenia_vm_method_t ilist_add_m = PROSCENIA_VM_HANDLE_NULL;
             if (h->vtable->find_method(h, list_cls, "System.Collections.IList.Add", 1u,
                                        &ilist_add_m) != PROSCENIA_SCRIPT_OK ||
                 ilist_add_m == PROSCENIA_VM_HANDLE_NULL) {
                 return PROSCENIA_SCRIPT_OK;
             }
             proscenia_vm_class_t uiv_cls =
                 self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "UIVertex");
             if (uiv_cls == PROSCENIA_VM_HANDLE_NULL) {
                 uiv_cls = self->resolve_class(h, "UnityEngine.TextRenderingModule", "UnityEngine",
                                               "UIVertex");
             }
             if (uiv_cls == PROSCENIA_VM_HANDLE_NULL) {
                 uiv_cls = self->resolve_class(h, "UnityEngine", "UnityEngine", "UIVertex");
             }
             if (uiv_cls == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
             proscenia_vm_object_t boxed = PROSCENIA_VM_HANDLE_NULL;
             if (h->vtable->create_object(h, uiv_cls, &boxed, out_err) != PROSCENIA_SCRIPT_OK ||
                 boxed == PROSCENIA_VM_HANDLE_NULL) {
                 return PROSCENIA_SCRIPT_OK;
             }
             proscenia_value_t add_arg{};
             add_arg.kind = PROSCENIA_VAL_OBJECT;
             add_arg.as.obj = boxed;
             for (int i = 0; i < 4; ++i) {
                 (void)h->vtable->invoke_method(h, ilist_add_m, list_obj, 1u, &add_arg, nullptr,
                                                out_err);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.TextGenerator::GetCharactersInternal", tr_noop},
        {"UnityEngine.TextGenerator::GetLinesInternal", tr_noop},
        {"UnityEngine.TextGenerator::Populate_Internal", rt_false},
        {"UnityEngine.TextGenerator::Populate_Internal_Injected", rt_false},
        {"UnityEngine.TextGenerator::get_rectExtents_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memset(argv[1].as.ptr, 0, sizeof(Rect));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Font::get_dynamic", rt_true},
        {"UnityEngine.Font::get_ascent",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 12;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Font::get_fontSize",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 16;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Font::get_lineHeight",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 20;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Font::get_material", null_obj},
        {"UnityEngine.Font::set_material", tr_noop},
        {"UnityEngine.Font::get_fontNames",
         [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res,
            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_OBJECT;
                 out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
                 if (h && h->vtable && h->vtable->create_string_array) {
                     (void)h->vtable->create_string_array(h, nullptr, 0, &out_res->as.obj, out_err);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Font::set_fontNames", tr_noop},
        {"UnityEngine.Font::get_characterInfo", null_obj},
        {"UnityEngine.Font::set_characterInfo", tr_noop},
        {"UnityEngine.Font::GetDefault", null_obj},
        {"UnityEngine.Font::HasCharacter", rt_false},
        {"UnityEngine.Font::GetOSInstalledFontNames",
         [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res,
            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_OBJECT;
                 out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
                 if (h && h->vtable && h->vtable->create_string_array) {
                     (void)h->vtable->create_string_array(h, nullptr, 0, &out_res->as.obj, out_err);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Font::Internal_CreateFont", tr_noop},
        {"UnityEngine.Font::Internal_CreateDynamicFont", tr_noop},
        {"UnityEngine.Font::GetCharacterInfo", rt_false},
        {"UnityEngine.Font::RequestCharactersInTexture", tr_noop},
        {"UnityEngine.TouchScreenKeyboard::get_isInPlaceEditingAllowed", app_get_is_editor},
        {"UnityEngine.TouchScreenKeyboard::get_isSupported", app_get_is_editor},
    };
    for (const auto& b : bindings) {
        out.add(b.sig, b.fn);
    }
}

} // namespace proscenia
