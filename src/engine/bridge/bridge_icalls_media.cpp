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

namespace proscenia {

using namespace bridge_detail;

namespace {

NativeAssetObject* vp_ensure_mut(UnityObjectBridge* self, proscenia_script_host_t* h,
                                 const proscenia_value_t& arg) {
    if (!self) return nullptr;
    auto* vp = self->find_native_mut(extract_native_ptr(h, arg));
    if (!vp && arg.kind == PROSCENIA_VAL_OBJECT && arg.as.obj != PROSCENIA_VM_HANDLE_NULL) {
        vp = self->attach_native(h, arg.as.obj, 328, "VideoPlayer");
    }
    return vp;
}

bool vp_read_bool_arg(const proscenia_value_t& v) noexcept {
    switch (v.kind) {
        case PROSCENIA_VAL_BOOL: return v.as.b != 0;
        case PROSCENIA_VAL_I32: return v.as.i32 != 0;
        case PROSCENIA_VAL_U32: return v.as.u32 != 0u;
        case PROSCENIA_VAL_I64: return v.as.i64 != 0;
        case PROSCENIA_VAL_U64: return v.as.u64 != 0u;
        default: return v.as.b != 0;
    }
}

std::string vp_read_str_arg(proscenia_script_host_t* h, const proscenia_value_t& v) {
    if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL) {
        return read_managed_string_utf8(h, v.as.obj, 4096u);
    }
    return uwr_read_span_or_str(v);
}

proscenia_script_status_t vp_ret_u16_str(proscenia_script_host_t* h, const std::u16string& s,
                                         uint32_t argc, const proscenia_value_t* argv,
                                         proscenia_value_t* out_res,
                                         proscenia_error_buf_t* out_err) {
    if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
        auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
        span->begin = s.empty() ? nullptr : s.data();
        span->length = static_cast<int32_t>(s.size());
        return PROSCENIA_SCRIPT_OK;
    }
    return return_managed_u16_str(h, s, out_res, out_err);
}

proscenia_script_status_t vp_ret_obj_or_ptr(proscenia_script_host_t* h,
                                            const NativeAssetObject* target, bool as_ptr,
                                            proscenia_value_t* out_res) {
    if (!out_res) return PROSCENIA_SCRIPT_OK;
    if (as_ptr) {
        out_res->kind = PROSCENIA_VAL_PTR;
        out_res->as.ptr = nullptr;
        if (target && target->gc_handle != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
            h->vtable->get_gc_handle_intptr) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, target->gc_handle, &gc_ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
    } else {
        out_res->kind = PROSCENIA_VAL_OBJECT;
        out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        if (target && target->gc_handle != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
            h->vtable->resolve_handle) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, target->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
    }
    return PROSCENIA_SCRIPT_OK;
}

} // namespace

void UnityObjectBridge::append_icalls_media(IcallBindingList& out) {
    auto anim_clip_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        (void)self->attach_native(h, argv[0].as.obj, 74, {});
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_create = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* c = new NativeAnimCurve();
        if (argc >= 1) {
            if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0 && span->length <= 100000) {
                    c->keys.resize(static_cast<size_t>(span->length));
                    std::memcpy(c->keys.data(), span->begin,
                                static_cast<size_t>(span->length) * sizeof(NativeAnimCurve::Key));
                }
            } else if (argv[0].kind == PROSCENIA_VAL_OBJECT &&
                       argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
                       h->vtable->get_array_data) {
                const void* raw = nullptr;
                size_t len = 0, esz = 0;
                if (h->vtable->get_array_data(h, argv[0].as.obj, &raw, &len, &esz) ==
                        PROSCENIA_SCRIPT_OK &&
                    raw && len > 0 && len <= 100000u && esz == sizeof(NativeAnimCurve::Key)) {
                    c->keys.resize(len);
                    std::memcpy(c->keys.data(), raw, len * sizeof(NativeAnimCurve::Key));
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = c;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_destroy = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                delete static_cast<NativeAnimCurve*>(p);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_add_key_fv = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t idx = -1;
        if (argc >= 3) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* c = static_cast<NativeAnimCurve*>(p);
                NativeAnimCurve::Key k{};
                k.time = argv[1].as.f32;
                k.value = argv[2].as.f32;
                auto it = std::lower_bound(
                    c->keys.begin(), c->keys.end(), k.time,
                    [](const NativeAnimCurve::Key& a, float t) { return a.time < t; });
                idx = static_cast<int32_t>(it - c->keys.begin());
                c->keys.insert(it, k);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_add_key_kf = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t idx = -1;
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* c = static_cast<NativeAnimCurve*>(p);
                NativeAnimCurve::Key k{};
                std::memcpy(&k, argv[1].as.ptr, sizeof(NativeAnimCurve::Key));
                auto it = std::lower_bound(
                    c->keys.begin(), c->keys.end(), k.time,
                    [](const NativeAnimCurve::Key& a, float t) { return a.time < t; });
                idx = static_cast<int32_t>(it - c->keys.begin());
                c->keys.insert(it, k);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_len = [](void*, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t len = 0;
        if (argc >= 1) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                len = static_cast<int32_t>(static_cast<NativeAnimCurve*>(p)->keys.size());
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = len;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_key = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                const auto* c = static_cast<const NativeAnimCurve*>(p);
                const int32_t idx = argv[1].as.i32;
                if (idx >= 0 && static_cast<size_t>(idx) < c->keys.size()) {
                    std::memcpy(argv[2].as.ptr, &c->keys[static_cast<size_t>(idx)],
                                sizeof(NativeAnimCurve::Key));
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_move_key = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t new_idx = -1;
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* c = static_cast<NativeAnimCurve*>(p);
                const int32_t idx = argv[1].as.i32;
                if (idx >= 0 && static_cast<size_t>(idx) < c->keys.size()) {
                    c->keys.erase(c->keys.begin() + idx);
                }
                NativeAnimCurve::Key k{};
                std::memcpy(&k, argv[2].as.ptr, sizeof(NativeAnimCurve::Key));
                auto it = std::lower_bound(
                    c->keys.begin(), c->keys.end(), k.time,
                    [](const NativeAnimCurve::Key& a, float t) { return a.time < t; });
                new_idx = static_cast<int32_t>(it - c->keys.begin());
                c->keys.insert(it, k);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = new_idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_remove_key = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* c = static_cast<NativeAnimCurve*>(p);
                const int32_t idx = argv[1].as.i32;
                if (idx >= 0 && static_cast<size_t>(idx) < c->keys.size()) {
                    c->keys.erase(c->keys.begin() + idx);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_clear_keys = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                static_cast<NativeAnimCurve*>(p)->keys.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_keys = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                auto* c = static_cast<NativeAnimCurve*>(p);
                auto* wrap = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
                wrap->data = c->keys.empty() ? nullptr : c->keys.data();
                wrap->size = static_cast<int32_t>(c->keys.size());
                wrap->update_flags = c->keys.empty() ? 0 : 1; // SizeChanged -> allocate and copy managed Keyframe[]
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_keys_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->create_object_array ||
            !h->vtable->write_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* c = static_cast<const NativeAnimCurve*>(uwr_extract_ptr(h, argv[0]));
        const auto cls_kf =
            self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Keyframe");
        if (cls_kf == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
        const size_t n = c ? c->keys.size() : 0u;
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, cls_kf, nullptr, n, &arr, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            arr != PROSCENIA_VM_HANDLE_NULL) {
            if (n > 0u) {
                (void)h->vtable->write_array_data(h, arr, 0u, c->keys.data(),
                                                  n * sizeof(NativeAnimCurve::Key));
            }
            if (out_res) out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_set_keys_span = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 2) return PROSCENIA_SCRIPT_OK;
        void* p = uwr_extract_ptr(h, argv[0]);
        if (!p) return PROSCENIA_SCRIPT_OK;
        auto* c = static_cast<NativeAnimCurve*>(p);
        c->keys.clear();
        if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
            if (span->begin && span->length > 0 && span->length <= 100000) {
                c->keys.resize(static_cast<size_t>(span->length));
                std::memcpy(c->keys.data(), span->begin,
                            static_cast<size_t>(span->length) * sizeof(NativeAnimCurve::Key));
            }
        } else if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                   argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
                   h->vtable->get_array_data) {
            const void* raw = nullptr;
            size_t len = 0, esz = 0;
            if (h->vtable->get_array_data(h, argv[1].as.obj, &raw, &len, &esz) ==
                    PROSCENIA_SCRIPT_OK &&
                raw && len > 0 && len <= 100000u && esz == sizeof(NativeAnimCurve::Key)) {
                c->keys.resize(len);
                std::memcpy(c->keys.data(), raw, len * sizeof(NativeAnimCurve::Key));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_pre_wrap = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = (argc >= 1) ? uwr_extract_ptr(h, argv[0]) : nullptr;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = p ? static_cast<const NativeAnimCurve*>(p)->pre_wrap : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_set_pre_wrap = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                static_cast<NativeAnimCurve*>(p)->pre_wrap = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_get_post_wrap = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* p = (argc >= 1) ? uwr_extract_ptr(h, argv[0]) : nullptr;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = p ? static_cast<const NativeAnimCurve*>(p)->post_wrap : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_set_post_wrap = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                static_cast<NativeAnimCurve*>(p)->post_wrap = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_curve_eval = [](void*, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        float val = (argc >= 2) ? argv[1].as.f32 : 0.0f;
        if (argc >= 2) {
            if (void* p = uwr_extract_ptr(h, argv[0])) {
                val = eval_anim_curve(*static_cast<const NativeAnimCurve*>(p), argv[1].as.f32);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = val;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mixer_find_groups = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || self->cls_audio_mixer_group_ == PROSCENIA_VM_HANDLE_NULL ||
            !h->vtable->create_object_array) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* mixer_nat =
            (argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
        std::string sub_path = (argc >= 2) ? uwr_read_span_or_str(argv[1]) : std::string{};
        while (!sub_path.empty() && sub_path.front() == '/') sub_path.erase(sub_path.begin());
        while (!sub_path.empty() && sub_path.back() == '/') sub_path.pop_back();

        std::vector<proscenia_vm_object_t> matched_objs;
        if (mixer_nat) {
            auto mit = self->audio_mixers_.find(mixer_nat);
            if (mit != self->audio_mixers_.end() && !mit->second.group_objects.empty() &&
                h->vtable->resolve_handle) {
                auto build_group_path = [](const NativeAssetObject* g) {
                    std::vector<std::string> parts;
                    const NativeAssetObject* cur = g;
                    for (int depth = 0; cur && depth < 32; ++depth) {
                        parts.push_back(cur->name_utf8);
                        if (cur->audio_mixer_parent_group == cur) break;
                        cur = cur->audio_mixer_parent_group;
                    }
                    std::string out;
                    for (size_t i = parts.size(); i > 0; --i) {
                        if (!out.empty()) out.push_back('/');
                        out += parts[i - 1u];
                    }
                    return out;
                };
                const std::string sub_low = to_lower_ascii(sub_path);
                auto matches_path = [&](const NativeAssetObject* g, bool case_insensitive) {
                    if (!g || g->destroyed) return false;
                    if (sub_path.empty()) return true;
                    const std::string full = build_group_path(g);
                    const std::string gn = case_insensitive ? to_lower_ascii(g->name_utf8) : g->name_utf8;
                    const std::string fp = case_insensitive ? to_lower_ascii(full) : full;
                    const std::string sp = case_insensitive ? sub_low : sub_path;
                    if (gn == sp || fp == sp) return true;
                    if (fp.size() > sp.size() && fp.starts_with(sp) && fp[sp.size()] == '/') {
                        return true;
                    }
                    if (fp.size() > sp.size() && fp.ends_with(sp) &&
                        fp[fp.size() - sp.size() - 1u] == '/') {
                        return true;
                    }
                    return false;
                };
                auto collect = [&](bool ci) {
                    for (NativeAssetObject* g : mit->second.group_objects) {
                        if (!matches_path(g, ci) || g->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                            continue;
                        }
                        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                        if (h->vtable->resolve_handle(h, g->gc_handle, &obj) ==
                                PROSCENIA_SCRIPT_OK &&
                            obj != PROSCENIA_VM_HANDLE_NULL) {
                            matched_objs.push_back(obj);
                        }
                    }
                };
                collect(false);
                if (matched_objs.empty() && !sub_path.empty()) {
                    collect(true);
                }
            }
        }
        if (matched_objs.empty() && h->vtable->create_object) {
            proscenia_vm_object_t grp = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_audio_mixer_group_, &grp, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                grp != PROSCENIA_VM_HANDLE_NULL) {
                NativeAssetObject* gn = self->attach_native(
                    h, grp, 243, sub_path.empty() ? "Master" : sub_path);
                if (mixer_nat) {
                    gn->audio_mixer_owner = mixer_nat;
                    auto& md = self->audio_mixers_[mixer_nat];
                    if (std::find(md.group_objects.begin(), md.group_objects.end(), gn) ==
                        md.group_objects.end()) {
                        md.group_objects.push_back(gn);
                    }
                    if (!md.master_group) md.master_group = gn;
                }
                matched_objs.push_back(grp);
            }
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, self->cls_audio_mixer_group_, matched_objs.data(),
                                           matched_objs.size(), &arr, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            out_res) {
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mixer_set_float = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 3) {
            NativeAssetObject* mixer_nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
            const std::string name = uwr_read_span_or_str(argv[1]);
            const float val = (argv[2].kind == PROSCENIA_VAL_F32) ? argv[2].as.f32
                              : (argv[2].kind == PROSCENIA_VAL_F64)
                                  ? static_cast<float>(argv[2].as.f64)
                                  : 0.0f;
            if (mixer_nat && !name.empty() && std::isfinite(val)) {
                auto& md = self->audio_mixers_[mixer_nat];
                const uint32_t crc = unity_crc32(name);
                if (auto pit = md.exposed_crc_to_param_index.find(crc);
                    pit != md.exposed_crc_to_param_index.end()) {
                    md.param_overrides[pit->second] = val;
                    ok = true;
                    log_message(LogLevel::Info, "[AUDIO] AudioMixer.SetFloat \"" + name +
                                                    "\" = " + std::to_string(val) + " dB");
                    self->notify_all_audio_volumes(mixer_nat);
                } else if (md.exposed_crc_to_param_index.empty()) {
                    md.unmapped_overrides[name] = val;
                    ok = true;
                    self->notify_all_audio_volumes(mixer_nat);
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mixer_get_float = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        float out_val = 0.0f;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 3) {
            const NativeAssetObject* mixer_nat = self->find_native(extract_native_ptr(h, argv[0]));
            const std::string name = uwr_read_span_or_str(argv[1]);
            if (mixer_nat && !name.empty()) {
                if (auto mit = self->audio_mixers_.find(mixer_nat);
                    mit != self->audio_mixers_.end()) {
                    const auto& md = mit->second;
                    const uint32_t crc = unity_crc32(name);
                    if (auto pit = md.exposed_crc_to_param_index.find(crc);
                        pit != md.exposed_crc_to_param_index.end()) {
                        const uint32_t pidx = pit->second;
                        if (auto ov = md.param_overrides.find(pidx);
                            ov != md.param_overrides.end()) {
                            out_val = ov->second;
                        } else if (pidx < md.default_values.size()) {
                            out_val = md.default_values[pidx];
                        }
                        ok = true;
                    } else if (auto uov = md.unmapped_overrides.find(name);
                               uov != md.unmapped_overrides.end()) {
                        out_val = uov->second;
                        ok = true;
                    }
                }
            }
            if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                std::memcpy(argv[2].as.ptr, &out_val, sizeof(float));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mixer_clear_float = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            NativeAssetObject* mixer_nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
            const std::string name = uwr_read_span_or_str(argv[1]);
            if (mixer_nat && !name.empty()) {
                if (auto mit = self->audio_mixers_.find(mixer_nat);
                    mit != self->audio_mixers_.end()) {
                    auto& md = mit->second;
                    const uint32_t crc = unity_crc32(name);
                    if (auto pit = md.exposed_crc_to_param_index.find(crc);
                        pit != md.exposed_crc_to_param_index.end()) {
                        md.param_overrides.erase(pit->second);
                        ok = true;
                        self->notify_all_audio_volumes(mixer_nat);
                    } else if (md.unmapped_overrides.erase(name) > 0u) {
                        ok = true;
                        self->notify_all_audio_volumes(mixer_nat);
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mixer_group_get_mixer_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* grp = self->find_native(extract_native_ptr(h, argv[0]));
        if (grp && grp->audio_mixer_owner &&
            grp->audio_mixer_owner->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, grp->audio_mixer_owner->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mixer_group_get_mixer_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* grp = self->find_native(extract_native_ptr(h, argv[0]));
        if (grp && grp->audio_mixer_owner &&
            grp->audio_mixer_owner->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, grp->audio_mixer_owner->gc_handle, &gc_ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_mixer_group = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                void* grp_ptr = extract_native_ptr(h, argv[1]);
                src->audio_output_mixer_group =
                    grp_ptr ? self->find_native_mut(grp_ptr) : nullptr;
                self->notify_audio_source_volume(src);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_mixer_group_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        if (src && src->audio_output_mixer_group &&
            src->audio_output_mixer_group->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, src->audio_output_mixer_group->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_mixer_group_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        if (src && src->audio_output_mixer_group &&
            src->audio_output_mixer_group->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, src->audio_output_mixer_group->gc_handle,
                                                &gc_ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto listener_get_volume = [](void* ud, proscenia_script_host_t*, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = self ? self->audio_listener_volume_ : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto listener_set_volume = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            const float v = (argv[0].kind == PROSCENIA_VAL_F32) ? argv[0].as.f32
                            : (argv[0].kind == PROSCENIA_VAL_F64)
                                ? static_cast<float>(argv[0].as.f64)
                                : self->audio_listener_volume_;
            if (std::isfinite(v)) {
                self->audio_listener_volume_ = std::max(0.0f, v);
                self->notify_all_audio_volumes(nullptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto listener_get_pause = [](void* ud, proscenia_script_host_t*, uint32_t,
                                 const proscenia_value_t*, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->audio_listener_pause_) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto listener_set_pause = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            self->audio_listener_pause_ = (argv[0].kind == PROSCENIA_VAL_BOOL)
                                              ? (argv[0].as.b != 0)
                                              : (argv[0].as.i32 != 0);
            self->notify_all_audio_volumes(nullptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto zero_f64 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            out_res->as.f64 = 0.0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_clip = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            auto* vp = vp_ensure_mut(self, h, argv[0]);
            auto* clip = self->find_native_mut(extract_native_ptr(h, argv[1]));
            if (vp) {
                const bool was_playing = vp->vp_playing;
                vp->vp_clip = clip;
                vp->vp_data_source = 0;
                vp->vp_prepared = false;
                vp->vp_time = 0.0;
                vp->vp_frame = -1;
                if (clip) {
                    vp->vp_width = clip->vc_width;
                    vp->vp_height = clip->vc_height;
                    vp->vp_frame_count = clip->vc_frame_count;
                    vp->vp_frame_rate = static_cast<float>(clip->vc_frame_rate);
                    vp->vp_length = (clip->vc_frame_rate > 0.0)
                                        ? (static_cast<double>(clip->vc_frame_count) /
                                           clip->vc_frame_rate)
                                        : 0.0;
                    vp->vp_audio_track_count =
                        static_cast<uint16_t>(clip->vc_audio_channels.size());
                } else {
                    vp->vp_width = 0;
                    vp->vp_height = 0;
                    vp->vp_frame_count = 0;
                    vp->vp_frame_rate = 0.0f;
                    vp->vp_length = 0.0;
                    vp->vp_audio_track_count = 0;
                }
                if (was_playing && clip) {
                    self->play_video_player(h, vp);
                } else {
                    self->release_video_player_runtime(vp);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_clip_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, vp ? vp->vp_clip : nullptr, false, out_res);
    };
    auto vp_get_clip_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, vp ? vp->vp_clip : nullptr, true, out_res);
    };
    auto vp_set_url = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                vp->vp_url = vp_read_str_arg(h, argv[1]);
                vp->vp_url_utf16 = utf8_to_utf16_basic(vp->vp_url);
                vp->vp_data_source = 1;
                vp->vp_prepared = false;
                self->release_video_player_runtime(vp);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_url = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                         proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        static const std::u16string kEmpty;
        return vp_ret_u16_str(h, vp ? vp->vp_url_utf16 : kEmpty, argc, argv, out_res, out_err);
    };
    auto vp_set_play_on_awake = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_play_on_awake = vp_read_bool_arg(argv[1]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_play_on_awake = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_play_on_awake) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_wait_first = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_wait_for_first_frame = vp_read_bool_arg(argv[1]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_wait_first = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!vp || vp->vp_wait_for_first_frame) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_skip_drop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_skip_on_drop = vp_read_bool_arg(argv[1]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_skip_drop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!vp || vp->vp_skip_on_drop) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_render_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_render_mode = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_render_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = vp ? vp->vp_render_mode : 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_aspect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_aspect_ratio = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_aspect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = vp ? vp->vp_aspect_ratio : 2;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_source = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_data_source = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_source = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = vp ? vp->vp_data_source : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_audio_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_audio_output_mode = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_audio_mode = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = vp ? vp->vp_audio_output_mode : 2;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_target_tex = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                vp->vp_target_texture = self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_target_tex_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, vp ? vp->vp_target_texture : nullptr, false, out_res);
    };
    auto vp_get_target_tex_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, vp ? vp->vp_target_texture : nullptr, true, out_res);
    };
    auto vp_get_tex_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, self ? self->get_video_player_output_texture(vp) : nullptr,
                                 false, out_res);
    };
    auto vp_get_tex_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, self ? self->get_video_player_output_texture(vp) : nullptr,
                                 true, out_res);
    };
    auto vp_set_target_cam = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                vp->vp_target_camera = self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_target_cam_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, vp ? vp->vp_target_camera : nullptr, false, out_res);
    };
    auto vp_get_target_cam_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, vp ? vp->vp_target_camera : nullptr, true, out_res);
    };
    auto vp_set_cam_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_target_camera_alpha = std::clamp(argv[1].as.f32, 0.0f, 1.0f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_cam_alpha = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = vp ? vp->vp_target_camera_alpha : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_mat_renderer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                vp->vp_target_material_renderer =
                    self->find_native_mut(extract_native_ptr(h, argv[1]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_mat_prop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                std::string p = vp_read_str_arg(h, argv[1]);
                vp->vp_target_material_property = p.empty() ? std::string("_MainTex") : std::move(p);
                vp->vp_target_material_property_utf16 =
                    utf8_to_utf16_basic(vp->vp_target_material_property);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_mat_prop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        static const std::u16string kDefault = u"_MainTex";
        return vp_ret_u16_str(h, vp ? vp->vp_target_material_property_utf16 : kDefault, argc, argv,
                              out_res, out_err);
    };
    auto vp_set_speed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_playback_speed = std::clamp(argv[1].as.f32, 0.0f, 16.0f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_speed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = vp ? vp->vp_playback_speed : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                self->seek_video_player(h, vp, argv[1].as.f64);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_frame = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                const double fps = vp->vp_frame_rate > 0.0f ? static_cast<double>(vp->vp_frame_rate)
                                                            : 30.0;
                const double t = static_cast<double>(std::max<int64_t>(0, argv[1].as.i64)) / fps;
                self->seek_video_player(h, vp, t);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_frame = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i64 = vp ? vp->vp_frame : -1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_length = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            if (nat && nat->class_id == 329) {
                out_res->as.f64 = (nat->vc_frame_rate > 0.0)
                                      ? (static_cast<double>(nat->vc_frame_count) /
                                         nat->vc_frame_rate)
                                      : 0.0;
            } else if (nat && nat->vp_length > 0.0) {
                out_res->as.f64 = nat->vp_length;
            } else {
                out_res->as.f64 = (nat && nat->vp_has_real_decoder) ? 0.0 : 0.1;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_frame_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_U64;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            if (nat && nat->class_id == 329) {
                out_res->as.u64 = nat->vc_frame_count;
            } else {
                out_res->as.u64 = nat ? nat->vp_frame_count : 0u;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_frame_rate = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            if (nat && nat->class_id == 329) {
                out_res->as.f32 = static_cast<float>(nat->vc_frame_rate);
            } else {
                out_res->as.f32 = nat ? nat->vp_frame_rate : 0.0f;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_width = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            if (nat && nat->class_id == 329) {
                out_res->as.i32 = static_cast<int32_t>(nat->vc_width);
            } else {
                out_res->as.i32 = nat ? static_cast<int32_t>(nat->vp_width) : 0;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_height = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            if (nat && nat->class_id == 329) {
                out_res->as.i32 = static_cast<int32_t>(nat->vc_height);
            } else {
                out_res->as.i32 = nat ? static_cast<int32_t>(nat->vp_height) : 0;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_audio_track_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* nat =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            if (nat && nat->class_id == 329) {
                out_res->as.i32 = static_cast<int32_t>(nat->vc_audio_channels.size());
            } else {
                out_res->as.i32 = nat ? static_cast<int32_t>(nat->vp_audio_track_count) : 0;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vc_get_orig_path = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vc =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        static const std::u16string kEmpty;
        return vp_ret_u16_str(h, vc ? vc->vc_original_path_utf16 : kEmpty, argc, argv, out_res,
                              out_err);
    };
    auto vc_get_audio_ch = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
            if (self && argc >= 2) {
                const auto* vc = self->find_native(extract_native_ptr(h, argv[0]));
                const int32_t idx = argv[1].as.i32;
                if (vc && idx >= 0 && static_cast<size_t>(idx) < vc->vc_audio_channels.size()) {
                    out_res->as.i32 =
                        static_cast<int32_t>(vc->vc_audio_channels[static_cast<size_t>(idx)]);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vc_get_audio_sr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
            if (self && argc >= 2) {
                const auto* vc = self->find_native(extract_native_ptr(h, argv[0]));
                const int32_t idx = argv[1].as.i32;
                if (vc && idx >= 0 && static_cast<size_t>(idx) < vc->vc_audio_sample_rates.size()) {
                    out_res->as.i32 =
                        static_cast<int32_t>(vc->vc_audio_sample_rates[static_cast<size_t>(idx)]);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vc_get_par_num = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* vc =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = vc ? static_cast<int32_t>(vc->vc_pixel_aspect_num) : 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vc_get_par_den = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* vc =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = vc ? static_cast<int32_t>(vc->vc_pixel_aspect_den) : 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vc_get_srgb = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vc =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!vc || vc->vc_srgb) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                vp->vp_loop = vp_read_bool_arg(argv[1]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_loop) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_ctrl_tracks = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_controlled_audio_track_count =
                    static_cast<uint16_t>(std::clamp(argv[1].as.i32, 0, 8));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_ctrl_tracks = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = vp ? static_cast<int32_t>(vp->vp_controlled_audio_track_count) : 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_send_fr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_send_frame_ready_events = vp_read_bool_arg(argv[1]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_send_fr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_send_frame_ready_events) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_target_audio = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 3) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                vp->vp_target_audio_source = self->find_native_mut(extract_native_ptr(h, argv[2]));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_target_audio_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, vp ? vp->vp_target_audio_source : nullptr, false, out_res);
    };
    auto vp_get_target_audio_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* vp =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        return vp_ret_obj_or_ptr(h, vp ? vp->vp_target_audio_source : nullptr, true, out_res);
    };
    auto vp_set_direct_vol = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_direct_volume = std::clamp(argv[2].as.f32, 0.0f, 1.0f);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_direct_vol = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = vp ? vp->vp_direct_volume : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_set_direct_mute = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_direct_mute = vp_read_bool_arg(argv[2]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_direct_mute = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_direct_mute) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_enable_audio_track = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3) {
            if (auto* vp = vp_ensure_mut(static_cast<UnityObjectBridge*>(ud), h, argv[0])) {
                vp->vp_audio_track_enabled = vp_read_bool_arg(argv[2]);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_is_audio_track_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!vp || vp->vp_audio_track_enabled) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_prepare = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                (void)self->prepare_video_player(h, vp);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_play = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                      const proscenia_value_t* argv, proscenia_value_t*,
                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = vp_ensure_mut(self, h, argv[0])) {
                self->play_video_player(h, vp);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_pause = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                       const proscenia_value_t* argv, proscenia_value_t*,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                self->pause_video_player(vp);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_stop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                      const proscenia_value_t* argv, proscenia_value_t*,
                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                self->stop_video_player(vp);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_step_forward = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* vp = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                self->step_video_player_forward(h, vp);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_prepared = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_prepared) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f64 = vp ? vp->vp_time : 0.0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_playing = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_playing) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto vp_get_paused = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* vp =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (vp && vp->vp_paused) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_clip = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!src) return PROSCENIA_SCRIPT_OK;
        void* clip_ptr = extract_native_ptr(h, argv[1]);
        src->bound_clip = clip_ptr ? self->find_native_mut(clip_ptr) : nullptr;
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_clip_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !out_res || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        if (src && src->bound_clip && src->bound_clip->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, src->bound_clip->gc_handle, &obj) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_clip = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        if (src && src->bound_clip && src->bound_clip->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->get_gc_handle_intptr && out_res) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, src->bound_clip->gc_handle, &gc_ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_loop = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_loop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (src && src->audio_loop) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_volume = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_volume = argv[1].as.f32;
                self->notify_audio_source_volume(src);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_volume = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = src ? src->audio_volume : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_pitch = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_pitch = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_pitch = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = src ? src->audio_pitch : 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_time = argv[1].as.f32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_time = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = src ? src->audio_time : 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_set_mute = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                src->audio_mute = (argv[1].as.b != 0);
                self->notify_audio_source_volume(src);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_mute = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (src && src->audio_mute) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_get_is_playing = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* src =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (src && src->audio_playing) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_play = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!src) return PROSCENIA_SCRIPT_OK;
        src->audio_paused = false;
        src->audio_playing = (src->bound_clip != nullptr);
        if (self->audio_play_cb_ && src->bound_clip) {
            const float vol = self->compute_audio_source_effective_volume(src);
            self->audio_play_cb_(*src, *src->bound_clip, src->audio_loop, vol, false);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_play_one_shot = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* clip = self->find_native(extract_native_ptr(h, argv[1]));
        if (!src || !clip) return PROSCENIA_SCRIPT_OK;
        const float scale = (argc >= 3 && argv[2].kind == PROSCENIA_VAL_F32) ? argv[2].as.f32 : 1.0f;
        if (self->audio_play_cb_) {
            const float vol = self->compute_audio_source_effective_volume(src, scale);
            self->audio_play_cb_(*src, *clip, false, vol, true);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_stop = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!src) return PROSCENIA_SCRIPT_OK;
        src->audio_playing = false;
        src->audio_paused = false;
        src->audio_time = 0.0f;
        if (self->audio_stop_cb_) {
            self->audio_stop_cb_(*src);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_pause = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (src->audio_playing) {
                    src->audio_paused = true;
                    src->audio_playing = false;
                    self->notify_audio_source_volume(src);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto audio_unpause = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* src = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (src->audio_paused && src->bound_clip != nullptr) {
                    src->audio_paused = false;
                    src->audio_playing = true;
                    self->notify_audio_source_volume(src);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_construct_internal = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object ||
            self->cls_audio_clip_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, self->cls_audio_clip_, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
            obj != PROSCENIA_VM_HANDLE_NULL) {
            (void)self->attach_native(h, obj, 83, "RuntimeAudioClip");
            if (out_res) out_res->as.obj = obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_create_user_sound = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 5) {
            if (auto* clip = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
                    clip->name_utf8.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
                    clip->name_utf16 = utf8_to_utf16_basic(clip->name_utf8);
                }
                clip->audio_samples = (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : 0;
                clip->audio_channels = (argv[3].kind == PROSCENIA_VAL_I32) ? argv[3].as.i32 : 2;
                clip->audio_frequency = (argv[4].kind == PROSCENIA_VAL_I32) ? argv[4].as.i32 : 44100;
                if (argc >= 6) {
                    clip->audio_is_stream = (argv[5].kind == PROSCENIA_VAL_BOOL)
                                                ? (argv[5].as.b != 0)
                                                : (argv[5].as.i32 != 0);
                }
                if (clip->audio_frequency > 0) {
                    clip->audio_length = static_cast<float>(clip->audio_samples) /
                                         static_cast<float>(clip->audio_frequency);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_get_length = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            const auto* clip =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.f32 = clip ? clip->audio_length : 0.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_get_samples = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* clip =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = clip ? clip->audio_samples : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_get_channels = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* clip =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = clip ? clip->audio_channels : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_get_frequency = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* clip =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = clip ? clip->audio_frequency : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto clip_load_state = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 2; // AudioDataLoadState.Loaded
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_string_to_hash = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t hash = 0;
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
            if (span->begin && span->length > 0) {
                std::string s;
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                for (int32_t i = 0; i < span->length; ++i) {
                    s.push_back(u16[i] < 0x80u ? static_cast<char>(u16[i]) : '?');
                }
                hash = static_cast<int32_t>(unity_string_to_hash(s));
            }
        } else if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
            hash = static_cast<int32_t>(unity_string_to_hash(
                std::string_view(argv[0].as.utf8.data, argv[0].as.utf8.length)));
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = hash;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_controller_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->resolve_handle || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        auto it = nat ? self->animators_.find(nat) : self->animators_.end();
        if (it == self->animators_.end() || !it->second.controller ||
            it->second.controller->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->resolve_handle(h, it->second.controller->gc_handle, &obj) ==
            PROSCENIA_SCRIPT_OK) {
            out_res->as.obj = obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_controller = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->get_gc_handle_intptr || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        auto it = nat ? self->animators_.find(nat) : self->animators_.end();
        if (it == self->animators_.end() || !it->second.controller ||
            it->second.controller->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* p = nullptr;
        if (h->vtable->get_gc_handle_intptr(h, it->second.controller->gc_handle, &p) ==
            PROSCENIA_SCRIPT_OK) {
            out_res->as.ptr = p;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_behaviours = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || !h->vtable->resolve_handle ||
            !h->vtable->create_object_array) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        auto it = nat ? self->animators_.find(nat) : self->animators_.end();
        std::vector<proscenia_vm_object_t> matched;
        if (it != self->animators_.end() && it->second.controller) {
            auto cit = self->anim_controllers_.find(it->second.controller);
            if (cit != self->anim_controllers_.end()) {
                for (const auto* smb : cit->second.behaviours) {
                    if (!smb || smb->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                    proscenia_vm_object_t so = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, smb->gc_handle, &so) != PROSCENIA_SCRIPT_OK ||
                        !so) {
                        continue;
                    }
                    if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                        argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL &&
                        h->vtable->is_instance_of_type) {
                        int32_t is_inst = 0;
                        if (h->vtable->is_instance_of_type(h, so, argv[1].as.obj, &is_inst) !=
                                PROSCENIA_SCRIPT_OK ||
                            is_inst == 0) {
                            continue;
                        }
                    }
                    matched.push_back(so);
                }
            }
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->create_object_array_from_type) {
            (void)h->vtable->create_object_array_from_type(h, argv[1].as.obj, matched.data(),
                                                           matched.size(), &arr, out_err);
        } else {
            (void)h->vtable->create_object_array(h, PROSCENIA_VM_HANDLE_NULL, matched.data(),
                                                 matched.size(), &arr, out_err);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_layer_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t lc = 1;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                    lc = std::max<int32_t>(1, static_cast<int32_t>(it->second.layer_weights.size()));
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = lc;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_get_layer_weight = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float w = 1.0f;
        if (self && argc >= 2) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                    const int32_t li = argv[1].as.i32;
                    if (li >= 0 && static_cast<size_t>(li) < it->second.layer_weights.size()) {
                        w = it->second.layer_weights[static_cast<size_t>(li)];
                    } else if (li > 0) {
                        w = 0.0f;
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = w;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct AnimStateOps {
        static void fill(const UnityObjectBridge* self, const NativeAssetObject* nat,
                         int32_t layer_index, void* out_ptr) {
            struct RawStateInfo {
                int32_t name = 0;
                int32_t path = 0;
                float norm_time = 0.0f;
                float length = 1.0f;
                float speed = 1.0f;
                float speed_mul = 1.0f;
                int32_t tag = 0;
                int32_t loop = 0;
            };
            RawStateInfo raw{};
            if (self && nat) {
                if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                    const size_t li = layer_index > 0 ? static_cast<size_t>(layer_index) : 0u;
                    int32_t st_idx = (li < it->second.cur_state_by_layer.size())
                                         ? it->second.cur_state_by_layer[li]
                                         : it->second.cur_state_index;
                    const float st_time = (li < it->second.state_time_by_layer.size())
                                              ? it->second.state_time_by_layer[li]
                                              : it->second.state_time;
                    int32_t clip_idx = 0;
                    if (it->second.controller) {
                        if (auto cit = self->anim_controllers_.find(it->second.controller);
                            cit != self->anim_controllers_.end()) {
                            if (!cit->second.states.empty()) {
                                const size_t si =
                                    (st_idx >= 0 &&
                                     static_cast<size_t>(st_idx) < cit->second.states.size())
                                        ? static_cast<size_t>(st_idx)
                                        : 0u;
                                const auto& st = cit->second.states[si];
                                raw.name = static_cast<int32_t>(st.name_hash);
                                raw.path = static_cast<int32_t>(st.full_path_hash);
                                raw.speed = st.speed;
                                raw.loop = st.loop ? 1 : 0;
                                clip_idx = st.clip_index;
                            }
                            if (clip_idx >= 0 &&
                                static_cast<size_t>(clip_idx) < cit->second.clips.size()) {
                                const auto* clip_nat =
                                    cit->second.clips[static_cast<size_t>(clip_idx)];
                                if (auto clit = self->anim_clips_.find(clip_nat);
                                    clit != self->anim_clips_.end()) {
                                    if (clit->second.stop_time > clit->second.start_time) {
                                        raw.length = clit->second.stop_time - clit->second.start_time;
                                    }
                                    raw.loop = (raw.loop || clit->second.looping) ? 1 : 0;
                                }
                            }
                        }
                    }
                    raw.norm_time = raw.length > 0.0f ? (st_time / raw.length) : 0.0f;
                }
            }
            std::memcpy(out_ptr, &raw, sizeof(raw));
        }
        static proscenia_script_status_t get_state_info(void* ud, proscenia_script_host_t* h,
                                                        uint32_t argc,
                                                        const proscenia_value_t* argv,
                                                        proscenia_value_t*,
                                                        proscenia_error_buf_t*) {
            // Animator.GetAnimatorStateInfo[_Injected](self, int layerIndex, int index, out AnimatorStateInfo info)
            if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
                auto* self = static_cast<UnityObjectBridge*>(ud);
                const NativeAssetObject* nat =
                    self ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
                const int32_t layer = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                fill(self, nat, layer, argv[3].as.ptr);
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_state_info_ret(void* ud, proscenia_script_host_t* h,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t*,
                                                            proscenia_error_buf_t*) {
            // Fallback for 3-arg GetCurrentAnimatorStateInfo[_Injected](self, layerIndex, out info).
            if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                auto* self = static_cast<UnityObjectBridge*>(ud);
                const NativeAssetObject* nat =
                    self ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
                const int32_t layer = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
                fill(self, nat, layer, argv[2].as.ptr);
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static void play_impl(UnityObjectBridge* self, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, bool fixed_time) {
            if (!self || argc < 2) return;
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            auto it = nat ? self->animators_.find(nat) : self->animators_.end();
            if (it == self->animators_.end() || !it->second.controller) return;
            auto cit = self->anim_controllers_.find(it->second.controller);
            if (cit == self->anim_controllers_.end()) return;
            uint32_t hash = 0;
            if (argv[1].kind == PROSCENIA_VAL_I32 || argv[1].kind == PROSCENIA_VAL_U32) {
                hash = static_cast<uint32_t>(argv[1].as.i32);
            } else {
                const std::string nm = uwr_read_span_or_str(argv[1]);
                if (!nm.empty()) hash = unity_crc32(nm);
            }
            const int32_t req_layer =
                (argc >= 3 && argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : -1;
            const float req_time =
                (argc >= 4 && argv[3].kind == PROSCENIA_VAL_F32 && std::isfinite(argv[3].as.f32))
                    ? argv[3].as.f32
                    : 0.0f;
            const auto& ctrl = cit->second;
            int32_t found_idx = -1;
            for (size_t si = 0; si < ctrl.states.size(); ++si) {
                const auto& st = ctrl.states[si];
                if (req_layer >= 0 && st.layer_index != req_layer) continue;
                if (st.name_hash == hash || st.full_path_hash == hash) {
                    found_idx = static_cast<int32_t>(si);
                    break;
                }
            }
            if (found_idx < 0) {
                // Retry matching across any layer if caller passed layer=-1 or mismatched index.
                for (size_t si = 0; si < ctrl.states.size(); ++si) {
                    const auto& st = ctrl.states[si];
                    if (st.name_hash == hash || st.full_path_hash == hash) {
                        found_idx = static_cast<int32_t>(si);
                        break;
                    }
                }
            }
            if (found_idx < 0) return;
            const auto& st = ctrl.states[static_cast<size_t>(found_idx)];
            const size_t li = st.layer_index >= 0 ? static_cast<size_t>(st.layer_index) : 0u;
            if (it->second.cur_state_by_layer.size() <= li) {
                it->second.cur_state_by_layer.resize(li + 1u, 0);
            }
            if (it->second.state_time_by_layer.size() <= li) {
                it->second.state_time_by_layer.resize(li + 1u, 0.0f);
            }
            if (it->second.layer_weights.size() <= li) {
                it->second.layer_weights.resize(li + 1u, 1.0f);
            }
            float clip_len = 1.0f;
            if (st.clip_index >= 0 && static_cast<size_t>(st.clip_index) < ctrl.clips.size()) {
                const auto* cn = ctrl.clips[static_cast<size_t>(st.clip_index)];
                if (auto clit = self->anim_clips_.find(cn); clit != self->anim_clips_.end()) {
                    if (clit->second.stop_time > clit->second.start_time) {
                        clip_len = clit->second.stop_time - clit->second.start_time;
                    }
                }
            }
            it->second.cur_state_by_layer[li] = found_idx;
            it->second.state_time_by_layer[li] = fixed_time ? req_time : (req_time * clip_len);
            if (li == 0u) {
                it->second.cur_state_index = found_idx;
                it->second.state_time = it->second.state_time_by_layer[0];
                it->second.initialized_smbs = false;
            }
        }
        static proscenia_script_status_t play_norm(void* ud, proscenia_script_host_t* h,
                                                   uint32_t argc, const proscenia_value_t* argv,
                                                   proscenia_value_t*, proscenia_error_buf_t*) {
            play_impl(static_cast<UnityObjectBridge*>(ud), h, argc, argv, false);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t play_fixed(void* ud, proscenia_script_host_t* h,
                                                    uint32_t argc, const proscenia_value_t* argv,
                                                    proscenia_value_t*, proscenia_error_buf_t*) {
            play_impl(static_cast<UnityObjectBridge*>(ud), h, argc, argv, true);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t cross_fade(void* ud, proscenia_script_host_t* h,
                                                    uint32_t argc, const proscenia_value_t* argv,
                                                    proscenia_value_t*, proscenia_error_buf_t*) {
            // CrossFade(int stateHash, float normalizedTransitionDuration, int layer, float normalizedTimeOffset)
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2) {
                proscenia_value_t mapped[4]{};
                mapped[0] = argv[0];
                mapped[1] = argv[1];
                if (argc >= 4) mapped[2] = argv[3];
                if (argc >= 5) mapped[3] = argv[4];
                play_impl(self, h, argc >= 5 ? 4u : (argc >= 4 ? 3u : 2u), mapped, false);
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t cross_fade_fixed(void* ud, proscenia_script_host_t* h,
                                                          uint32_t argc,
                                                          const proscenia_value_t* argv,
                                                          proscenia_value_t*,
                                                          proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2) {
                proscenia_value_t mapped[4]{};
                mapped[0] = argv[0];
                mapped[1] = argv[1];
                if (argc >= 4) mapped[2] = argv[3];
                if (argc >= 5) mapped[3] = argv[4];
                play_impl(self, h, argc >= 5 ? 4u : (argc >= 4 ? 3u : 2u), mapped, true);
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t set_layer_weight(void* ud, proscenia_script_host_t* h,
                                                          uint32_t argc,
                                                          const proscenia_value_t* argv,
                                                          proscenia_value_t*,
                                                          proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 3 && argv[1].kind == PROSCENIA_VAL_I32 &&
                argv[2].kind == PROSCENIA_VAL_F32) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        const int32_t li = argv[1].as.i32;
                        if (li >= 0 && li < 64) {
                            if (it->second.layer_weights.size() <= static_cast<size_t>(li)) {
                                it->second.layer_weights.resize(static_cast<size_t>(li) + 1u, 0.0f);
                            }
                            it->second.layer_weights[static_cast<size_t>(li)] =
                                std::clamp(argv[2].as.f32, 0.0f, 1.0f);
                        }
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t set_speed(void* ud, proscenia_script_host_t* h,
                                                   uint32_t argc, const proscenia_value_t* argv,
                                                   proscenia_value_t*, proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_F32) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        it->second.speed = std::max(0.0f, argv[1].as.f32);
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_speed(void* ud, proscenia_script_host_t* h,
                                                   uint32_t argc, const proscenia_value_t* argv,
                                                   proscenia_value_t* out_res,
                                                   proscenia_error_buf_t*) {
            float spd = 1.0f;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 1) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        spd = it->second.speed;
                    }
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_F32;
                out_res->as.f32 = spd;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t update_now(void* ud, proscenia_script_host_t* h,
                                                    uint32_t argc, const proscenia_value_t* argv,
                                                    proscenia_value_t*, proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && h && argc >= 2 && argv[1].kind == PROSCENIA_VAL_F32) {
                self->step_animators(h, std::max(0.0f, argv[1].as.f32));
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static uint32_t param_hash_from_arg(proscenia_script_host_t* h,
                                            const proscenia_value_t& v) {
            if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) {
                return static_cast<uint32_t>(v.as.i32);
            }
            std::string nm;
            if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                nm = read_managed_string_utf8(h, v.as.obj, 256u);
            } else {
                nm = uwr_read_span_or_str(v);
            }
            return nm.empty() ? 0u : unity_crc32(nm);
        }
        static bool arg_to_bool(const proscenia_value_t& v) noexcept {
            if (v.kind == PROSCENIA_VAL_BOOL) return v.as.b != 0;
            if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) return v.as.i32 != 0;
            return false;
        }
        static float arg_to_f32(const proscenia_value_t& v) noexcept {
            if (v.kind == PROSCENIA_VAL_F32) return v.as.f32;
            if (v.kind == PROSCENIA_VAL_F64) return static_cast<float>(v.as.f64);
            if (v.kind == PROSCENIA_VAL_I32) return static_cast<float>(v.as.i32);
            return 0.0f;
        }
        static int32_t arg_to_i32(const proscenia_value_t& v) noexcept {
            if (v.kind == PROSCENIA_VAL_I32 || v.kind == PROSCENIA_VAL_U32) return v.as.i32;
            if (v.kind == PROSCENIA_VAL_BOOL) return v.as.b != 0 ? 1 : 0;
            return 0;
        }
        static proscenia_script_status_t set_bool(void* ud, proscenia_script_host_t* h,
                                                  uint32_t argc, const proscenia_value_t* argv,
                                                  proscenia_value_t*, proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 3) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        it->second.param_bools[param_hash_from_arg(h, argv[1])] =
                            arg_to_bool(argv[2]);
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_bool(void* ud, proscenia_script_host_t* h,
                                                  uint32_t argc, const proscenia_value_t* argv,
                                                  proscenia_value_t* out_res,
                                                  proscenia_error_buf_t*) {
            bool val = false;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        const uint32_t id = param_hash_from_arg(h, argv[1]);
                        if (auto pit = it->second.param_bools.find(id);
                            pit != it->second.param_bools.end()) {
                            val = pit->second;
                        }
                    }
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = val ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t set_float(void* ud, proscenia_script_host_t* h,
                                                   uint32_t argc, const proscenia_value_t* argv,
                                                   proscenia_value_t*, proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 3) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        const float fv = arg_to_f32(argv[2]);
                        if (std::isfinite(fv)) {
                            it->second.param_floats[param_hash_from_arg(h, argv[1])] = fv;
                        }
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_float(void* ud, proscenia_script_host_t* h,
                                                   uint32_t argc, const proscenia_value_t* argv,
                                                   proscenia_value_t* out_res,
                                                   proscenia_error_buf_t*) {
            float val = 0.0f;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        const uint32_t id = param_hash_from_arg(h, argv[1]);
                        if (auto pit = it->second.param_floats.find(id);
                            pit != it->second.param_floats.end()) {
                            val = pit->second;
                        }
                    }
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_F32;
                out_res->as.f32 = val;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t set_int(void* ud, proscenia_script_host_t* h,
                                                 uint32_t argc, const proscenia_value_t* argv,
                                                 proscenia_value_t*, proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 3) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        it->second.param_ints[param_hash_from_arg(h, argv[1])] =
                            arg_to_i32(argv[2]);
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_int(void* ud, proscenia_script_host_t* h,
                                                 uint32_t argc, const proscenia_value_t* argv,
                                                 proscenia_value_t* out_res,
                                                 proscenia_error_buf_t*) {
            int32_t val = 0;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        const uint32_t id = param_hash_from_arg(h, argv[1]);
                        if (auto pit = it->second.param_ints.find(id);
                            pit != it->second.param_ints.end()) {
                            val = pit->second;
                        }
                    }
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = val;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t set_trigger(void* ud, proscenia_script_host_t* h,
                                                     uint32_t argc, const proscenia_value_t* argv,
                                                     proscenia_value_t*, proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        it->second.param_triggers.insert(param_hash_from_arg(h, argv[1]));
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t reset_trigger(void* ud, proscenia_script_host_t* h,
                                                       uint32_t argc, const proscenia_value_t* argv,
                                                       proscenia_value_t*, proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2) {
                if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->animators_.find(nat); it != self->animators_.end()) {
                        it->second.param_triggers.erase(param_hash_from_arg(h, argv[1]));
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    struct AudioSampleOps {
        static bool read_clip_channel(UnityObjectBridge* self, const NativeAssetObject* clip,
                                      uint64_t offset_frames, uint32_t count, int32_t channel,
                                      float* out_buf) {
            if (!self || !clip || !out_buf || count == 0u) return false;
            std::memset(out_buf, 0, count * sizeof(float));
            if (auto it = self->clip_pcm_samples_.find(clip);
                it != self->clip_pcm_samples_.end() && !it->second.empty()) {
                const uint32_t ch =
                    clip->audio_channels > 0 ? static_cast<uint32_t>(clip->audio_channels) : 1u;
                const uint64_t total_frames = it->second.size() / ch;
                const uint32_t c_idx = (channel >= 0 && static_cast<uint32_t>(channel) < ch)
                                           ? static_cast<uint32_t>(channel)
                                           : 0u;
                for (uint32_t i = 0; i < count; ++i) {
                    const uint64_t fi = offset_frames + i;
                    if (fi >= total_frames) break;
                    out_buf[i] = it->second[fi * ch + c_idx];
                }
                return true;
            }
            if (self->audio_sample_cb_) {
                return self->audio_sample_cb_(*clip, offset_frames, count, channel, out_buf);
            }
            return false;
        }
        static bool fill_source_output(UnityObjectBridge* self, proscenia_script_host_t* h,
                                       uint32_t argc, const proscenia_value_t* argv, float* dst,
                                       uint32_t count, int32_t channel) {
            std::memset(dst, 0, count * sizeof(float));
            if (!self || !h || argc < 1) return false;
            const auto* src = self->find_native(extract_native_ptr(h, argv[0]));
            if (!src || src->class_id != 82 || !src->audio_playing || src->audio_paused ||
                src->audio_mute || !src->bound_clip) {
                return false;
            }
            const auto* clip = src->bound_clip;
            const int32_t freq = clip->audio_frequency > 0 ? clip->audio_frequency : 44100;
            const uint64_t offset =
                src->audio_time > 0.0f
                    ? static_cast<uint64_t>(static_cast<double>(src->audio_time) * freq)
                    : 0u;
            if (!read_clip_channel(self, clip, offset, count, channel, dst)) return false;
            const float gain = self->compute_audio_source_effective_volume(src);
            if (gain != 1.0f) {
                for (uint32_t i = 0; i < count; ++i) dst[i] *= gain;
            }
            return true;
        }
        static proscenia_script_status_t get_output_data(void* ud, proscenia_script_host_t* h,
                                                         uint32_t argc,
                                                         const proscenia_value_t* argv,
                                                         proscenia_value_t*,
                                                         proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
            const int32_t ch = (argc >= 3 && argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : 0;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                auto* wrap = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
                if (wrap->data && wrap->size > 0 && wrap->size <= 65536) {
                    (void)fill_source_output(self, h, argc, argv, static_cast<float*>(wrap->data),
                                             static_cast<uint32_t>(wrap->size), ch);
                }
            } else if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                       argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_array_data &&
                       h->vtable->write_array_data) {
                const void* ptr = nullptr;
                size_t len = 0;
                size_t elem_sz = 0;
                if (h->vtable->get_array_data(h, argv[1].as.obj, &ptr, &len, &elem_sz) ==
                        PROSCENIA_SCRIPT_OK &&
                    ptr && elem_sz == sizeof(float) && len > 0u) {
                    const uint32_t cnt = std::min<uint32_t>(static_cast<uint32_t>(len), 65536u);
                    std::vector<float> tmp(cnt, 0.0f);
                    (void)fill_source_output(self, h, argc, argv, tmp.data(), cnt, ch);
                    (void)h->vtable->write_array_data(h, argv[1].as.obj, 0u, tmp.data(),
                                                      cnt * sizeof(float));
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_spectrum_data(void* ud, proscenia_script_host_t* h,
                                                           uint32_t argc,
                                                           const proscenia_value_t* argv,
                                                           proscenia_value_t*,
                                                           proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
            const int32_t ch = (argc >= 3 && argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32 : 0;
            float* dst = nullptr;
            uint32_t n = 0;
            bool write_back_managed = false;
            std::vector<float> managed_dst;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                auto* wrap = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
                if (wrap->data && wrap->size > 0 && wrap->size <= 8192) {
                    dst = static_cast<float*>(wrap->data);
                    n = static_cast<uint32_t>(wrap->size);
                }
            } else if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                       argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_array_data &&
                       h->vtable->write_array_data) {
                const void* ptr = nullptr;
                size_t len = 0;
                size_t elem_sz = 0;
                if (h->vtable->get_array_data(h, argv[1].as.obj, &ptr, &len, &elem_sz) ==
                        PROSCENIA_SCRIPT_OK &&
                    ptr && elem_sz == sizeof(float) && len > 0u) {
                    n = std::min<uint32_t>(static_cast<uint32_t>(len), 8192u);
                    managed_dst.assign(n, 0.0f);
                    dst = managed_dst.data();
                    write_back_managed = true;
                }
            }
            if (!dst || n == 0u) return PROSCENIA_SCRIPT_OK;
            // Compute Hann-windowed radix-2 FFT magnitudes of the active output window.
            uint32_t fft_n = 1u;
            while (fft_n < n && fft_n < 8192u) fft_n <<= 1u;
            std::vector<float> re(fft_n, 0.0f);
            std::vector<float> im(fft_n, 0.0f);
            if (!fill_source_output(self, h, argc, argv, re.data(), fft_n, ch)) {
                std::memset(dst, 0, n * sizeof(float));
                if (write_back_managed) {
                    (void)h->vtable->write_array_data(h, argv[1].as.obj, 0u, dst,
                                                      n * sizeof(float));
                }
                return PROSCENIA_SCRIPT_OK;
            }
            constexpr float kTwoPi = 6.28318530718f;
            for (uint32_t i = 0; i < fft_n; ++i) {
                const float w = 0.5f * (1.0f - std::cos(kTwoPi * static_cast<float>(i) /
                                                        static_cast<float>(fft_n)));
                re[i] *= w;
            }
            for (uint32_t i = 1, j = 0; i < fft_n; ++i) {
                uint32_t bit = fft_n >> 1u;
                for (; j & bit; bit >>= 1u) j ^= bit;
                j ^= bit;
                if (i < j) std::swap(re[i], re[j]);
            }
            for (uint32_t len = 2; len <= fft_n; len <<= 1u) {
                const float ang = -kTwoPi / static_cast<float>(len);
                const float wlr = std::cos(ang);
                const float wli = std::sin(ang);
                for (uint32_t i = 0; i < fft_n; i += len) {
                    float wr = 1.0f, wi = 0.0f;
                    const uint32_t half = len >> 1u;
                    for (uint32_t j = 0; j < half; ++j) {
                        const float vr = re[i + j + half] * wr - im[i + j + half] * wi;
                        const float vi = re[i + j + half] * wi + im[i + j + half] * wr;
                        re[i + j + half] = re[i + j] - vr;
                        im[i + j + half] = im[i + j] - vi;
                        re[i + j] += vr;
                        im[i + j] += vi;
                        const float nwr = wr * wlr - wi * wli;
                        wi = wr * wli + wi * wlr;
                        wr = nwr;
                    }
                }
            }
            const float inv = 1.0f / static_cast<float>(fft_n);
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t bin = i < (fft_n >> 1u) ? i : ((fft_n >> 1u) - 1u);
                dst[i] = std::sqrt(re[bin] * re[bin] + im[bin] * im[bin]) * inv;
            }
            if (write_back_managed) {
                (void)h->vtable->write_array_data(h, argv[1].as.obj, 0u, dst, n * sizeof(float));
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t clip_get_data(void* ud, proscenia_script_host_t* h,
                                                       uint32_t argc, const proscenia_value_t* argv,
                                                       proscenia_value_t* out_res,
                                                       proscenia_error_buf_t*) {
            bool ok = false;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && h && argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT &&
                argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_array_data &&
                h->vtable->write_array_data) {
                const auto* clip = self->find_native(extract_native_ptr(h, argv[0]));
                const void* ptr = nullptr;
                size_t len = 0;
                size_t elem_sz = 0;
                if (clip && h->vtable->get_array_data(h, argv[1].as.obj, &ptr, &len, &elem_sz) ==
                                PROSCENIA_SCRIPT_OK &&
                    ptr && elem_sz == sizeof(float) && len > 0u) {
                    const uint32_t ch =
                        clip->audio_channels > 0 ? static_cast<uint32_t>(clip->audio_channels) : 1u;
                    const uint32_t total = static_cast<uint32_t>(len);
                    const uint32_t frames = total / ch;
                    const uint64_t off_frames =
                        (argc >= 3 && argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 > 0)
                            ? static_cast<uint64_t>(argv[2].as.i32)
                            : 0u;
                    std::vector<float> dst(total, 0.0f);
                    std::vector<float> ch_buf(frames, 0.0f);
                    for (uint32_t ci = 0; ci < ch; ++ci) {
                        if (read_clip_channel(self, clip, off_frames, frames,
                                              static_cast<int32_t>(ci), ch_buf.data())) {
                            ok = true;
                            for (uint32_t fi = 0; fi < frames; ++fi) {
                                dst[fi * ch + ci] = ch_buf[fi];
                            }
                        }
                    }
                    (void)h->vtable->write_array_data(h, argv[1].as.obj, 0u, dst.data(),
                                                      total * sizeof(float));
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = ok ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t clip_set_data(void* ud, proscenia_script_host_t* h,
                                                       uint32_t argc, const proscenia_value_t* argv,
                                                       proscenia_value_t* out_res,
                                                       proscenia_error_buf_t*) {
            bool ok = false;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && h && argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT &&
                argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_array_data) {
                const auto* clip = self->find_native(extract_native_ptr(h, argv[0]));
                const void* ptr = nullptr;
                size_t len = 0;
                size_t elem_sz = 0;
                if (clip && h->vtable->get_array_data(h, argv[1].as.obj, &ptr, &len, &elem_sz) ==
                                PROSCENIA_SCRIPT_OK &&
                    ptr && elem_sz == sizeof(float) && len > 0u) {
                    const uint32_t ch =
                        clip->audio_channels > 0 ? static_cast<uint32_t>(clip->audio_channels) : 1u;
                    const size_t src_floats = len;
                    const uint64_t off_frames =
                        (argc >= 3 && argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 > 0)
                            ? static_cast<uint64_t>(argv[2].as.i32)
                            : 0u;
                    auto& pcm = self->clip_pcm_samples_[clip];
                    const size_t need = static_cast<size_t>(off_frames) * ch + src_floats;
                    if (need <= 64u * 1024u * 1024u) {
                        if (pcm.size() < need) pcm.resize(need, 0.0f);
                        std::memcpy(pcm.data() + static_cast<size_t>(off_frames) * ch, ptr,
                                    src_floats * sizeof(float));
                        ok = true;
                    }
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = ok ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    auto anim_get_state_info = &AnimStateOps::get_state_info;
    auto anim_get_state_info_ret = &AnimStateOps::get_state_info_ret;
    auto anim_get_clip_info = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->create_object ||
            !h->vtable->create_object_array || self->cls_anim_clip_info_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const NativeAssetObject* clip_nat = nullptr;
        if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
            if (auto it = self->animators_.find(nat);
                it != self->animators_.end() && it->second.controller) {
                if (auto cit = self->anim_controllers_.find(it->second.controller);
                    cit != self->anim_controllers_.end() && !cit->second.clips.empty()) {
                    const size_t idx =
                        (it->second.cur_state_index >= 0 &&
                         static_cast<size_t>(it->second.cur_state_index) <
                             cit->second.clips.size())
                            ? static_cast<size_t>(it->second.cur_state_index)
                            : 0u;
                    clip_nat = cit->second.clips[idx];
                }
            }
        }
        std::vector<proscenia_vm_object_t> items;
        if (clip_nat) {
            proscenia_vm_object_t ci = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_anim_clip_info_, &ci, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                ci != PROSCENIA_VM_HANDLE_NULL) {
                size_t need = 0;
                if (h->vtable->get_serializable_fields &&
                    h->vtable->get_serializable_fields(h, self->cls_anim_clip_info_, nullptr, 0,
                                                       &need) == PROSCENIA_SCRIPT_OK &&
                    need > 0) {
                    std::vector<proscenia_field_desc_t> flds(need);
                    if (h->vtable->get_serializable_fields(h, self->cls_anim_clip_info_, flds.data(),
                                                           need, &need) == PROSCENIA_SCRIPT_OK) {
                        for (const auto& f : flds) {
                            if (!f.name) continue;
                            if (std::strcmp(f.name, "m_ClipInstanceID") == 0) {
                                int32_t iid = clip_nat->instance_id;
                                (void)h->vtable->set_field_data(h, ci, f.field_id, f.kind, &iid, 4);
                            } else if (std::strcmp(f.name, "m_Weight") == 0) {
                                float w = 1.0f;
                                (void)h->vtable->set_field_data(h, ci, f.field_id, f.kind, &w, 4);
                            }
                        }
                    }
                }
                items.push_back(ci);
            }
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        (void)h->vtable->create_object_array(h, self->cls_anim_clip_info_, items.data(),
                                             items.size(), &arr, out_err);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_clip_info_resolve_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->resolve_handle || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const int32_t iid = argv[0].as.i32;
        if (const auto* nat = self->find_by_instance_id(iid);
            nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_clip_info_resolve = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->get_gc_handle_intptr || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const int32_t iid = argv[0].as.i32;
        if (const auto* nat = self->find_by_instance_id(iid);
            nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_clip_get_length = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float len = 0.0f;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->anim_clips_.find(nat); it != self->anim_clips_.end()) {
                    if (it->second.stop_time > it->second.start_time) {
                        len = it->second.stop_time - it->second.start_time;
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = len;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto anim_clip_get_events = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->create_object ||
            !h->vtable->create_object_array ||
            self->cls_animation_event_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        auto it = nat ? self->anim_clips_.find(nat) : self->anim_clips_.end();
        std::vector<proscenia_vm_object_t> items;
        std::vector<proscenia_vm_gc_handle_t> pins;
        if (it != self->anim_clips_.end()) {
            size_t need = 0;
            (void)h->vtable->get_serializable_fields(h, self->cls_animation_event_, nullptr, 0,
                                                     &need);
            std::vector<proscenia_field_desc_t> flds(need);
            if (need > 0) {
                (void)h->vtable->get_serializable_fields(h, self->cls_animation_event_, flds.data(),
                                                         need, &need);
            }
            for (const auto& ev : it->second.events) {
                proscenia_vm_object_t eo = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, self->cls_animation_event_, &eo, out_err) !=
                        PROSCENIA_SCRIPT_OK ||
                    eo == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                if (h->vtable->retain_handle) {
                    proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->retain_handle(h, eo, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                        gh != PROSCENIA_VM_HANDLE_NULL) {
                        pins.push_back(gh);
                    }
                }
                for (const auto& f : flds) {
                    if (!f.name) continue;
                    if (std::strcmp(f.name, "m_Time") == 0) {
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &ev.time, 4);
                    } else if (std::strcmp(f.name, "m_FunctionName") == 0) {
                        proscenia_utf8_view_t uv{ev.function_name.data(), ev.function_name.size()};
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &uv, sizeof(uv));
                    } else if (std::strcmp(f.name, "m_Data") == 0) {
                        proscenia_utf8_view_t uv{ev.string_param.data(), ev.string_param.size()};
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &uv, sizeof(uv));
                    } else if (std::strcmp(f.name, "m_FloatParameter") == 0) {
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &ev.float_param,
                                                        4);
                    } else if (std::strcmp(f.name, "m_IntParameter") == 0) {
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &ev.int_param,
                                                        4);
                    } else if (std::strcmp(f.name, "m_MessageOptions") == 0) {
                        (void)h->vtable->set_field_data(h, eo, f.field_id, f.kind, &ev.msg_options,
                                                        4);
                    }
                }
                items.push_back(eo);
            }
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        (void)h->vtable->create_object_array(h, self->cls_animation_event_, items.data(),
                                             items.size(), &arr, out_err);
        if (h->vtable->release_handle) {
            for (auto gh : pins) h->vtable->release_handle(h, gh);
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    const struct { const char* sig; proscenia_icall_fn fn; } bindings[] = {
        {"UnityEngine.Audio.AudioMixer::FindMatchingGroups", mixer_find_groups},
        {"UnityEngine.Audio.AudioMixer::FindMatchingGroups_Injected", mixer_find_groups},
        {"UnityEngine.Audio.AudioMixer::SetFloat", mixer_set_float},
        {"UnityEngine.Audio.AudioMixer::SetFloat_Injected", mixer_set_float},
        {"UnityEngine.Audio.AudioMixer::GetFloat", mixer_get_float},
        {"UnityEngine.Audio.AudioMixer::GetFloat_Injected", mixer_get_float},
        {"UnityEngine.Audio.AudioMixer::ClearFloat", mixer_clear_float},
        {"UnityEngine.Audio.AudioMixer::ClearFloat_Injected", mixer_clear_float},
        {"UnityEngine.Video.VideoPlayer::set_playOnAwake", vp_set_play_on_awake},
        {"UnityEngine.Video.VideoPlayer::set_playOnAwake_Injected", vp_set_play_on_awake},
        {"UnityEngine.Video.VideoPlayer::get_playOnAwake", vp_get_play_on_awake},
        {"UnityEngine.Video.VideoPlayer::get_playOnAwake_Injected", vp_get_play_on_awake},
        {"UnityEngine.Video.VideoPlayer::set_isLooping_Injected", vp_set_loop},
        {"UnityEngine.Video.VideoPlayer::get_isLooping_Injected", vp_get_loop},
        {"UnityEngine.Video.VideoPlayer::set_skipOnDrop", vp_set_skip_drop},
        {"UnityEngine.Video.VideoPlayer::set_skipOnDrop_Injected", vp_set_skip_drop},
        {"UnityEngine.Video.VideoPlayer::get_skipOnDrop", vp_get_skip_drop},
        {"UnityEngine.Video.VideoPlayer::get_skipOnDrop_Injected", vp_get_skip_drop},
        {"UnityEngine.Video.VideoPlayer::set_renderMode", vp_set_render_mode},
        {"UnityEngine.Video.VideoPlayer::set_renderMode_Injected", vp_set_render_mode},
        {"UnityEngine.Video.VideoPlayer::get_renderMode", vp_get_render_mode},
        {"UnityEngine.Video.VideoPlayer::get_renderMode_Injected", vp_get_render_mode},
        {"UnityEngine.Video.VideoPlayer::set_aspectRatio", vp_set_aspect},
        {"UnityEngine.Video.VideoPlayer::set_aspectRatio_Injected", vp_set_aspect},
        {"UnityEngine.Video.VideoPlayer::get_aspectRatio", vp_get_aspect},
        {"UnityEngine.Video.VideoPlayer::get_aspectRatio_Injected", vp_get_aspect},
        {"UnityEngine.Video.VideoPlayer::set_audioOutputMode", vp_set_audio_mode},
        {"UnityEngine.Video.VideoPlayer::set_audioOutputMode_Injected", vp_set_audio_mode},
        {"UnityEngine.Video.VideoPlayer::get_audioOutputMode", vp_get_audio_mode},
        {"UnityEngine.Video.VideoPlayer::get_audioOutputMode_Injected", vp_get_audio_mode},
        {"UnityEngine.Video.VideoPlayer::set_source", vp_set_source},
        {"UnityEngine.Video.VideoPlayer::set_source_Injected", vp_set_source},
        {"UnityEngine.Video.VideoPlayer::get_source", vp_get_source},
        {"UnityEngine.Video.VideoPlayer::get_source_Injected", vp_get_source},
        {"UnityEngine.Video.VideoPlayer::set_waitForFirstFrame", vp_set_wait_first},
        {"UnityEngine.Video.VideoPlayer::set_waitForFirstFrame_Injected", vp_set_wait_first},
        {"UnityEngine.Video.VideoPlayer::get_waitForFirstFrame", vp_get_wait_first},
        {"UnityEngine.Video.VideoPlayer::get_waitForFirstFrame_Injected", vp_get_wait_first},
        {"UnityEngine.Video.VideoPlayer::set_targetTexture", vp_set_target_tex},
        {"UnityEngine.Video.VideoPlayer::set_targetTexture_Injected", vp_set_target_tex},
        {"UnityEngine.Video.VideoPlayer::get_targetTexture", vp_get_target_tex_obj},
        {"UnityEngine.Video.VideoPlayer::get_targetTexture_Injected", vp_get_target_tex_ptr},
        {"UnityEngine.Video.VideoPlayer::set_targetCamera", vp_set_target_cam},
        {"UnityEngine.Video.VideoPlayer::set_targetCamera_Injected", vp_set_target_cam},
        {"UnityEngine.Video.VideoPlayer::get_targetCamera", vp_get_target_cam_obj},
        {"UnityEngine.Video.VideoPlayer::get_targetCamera_Injected", vp_get_target_cam_ptr},
        {"UnityEngine.Video.VideoPlayer::set_targetCameraAlpha", vp_set_cam_alpha},
        {"UnityEngine.Video.VideoPlayer::set_targetCameraAlpha_Injected", vp_set_cam_alpha},
        {"UnityEngine.Video.VideoPlayer::get_targetCameraAlpha", vp_get_cam_alpha},
        {"UnityEngine.Video.VideoPlayer::get_targetCameraAlpha_Injected", vp_get_cam_alpha},
        {"UnityEngine.Video.VideoPlayer::set_targetMaterialRenderer", vp_set_mat_renderer},
        {"UnityEngine.Video.VideoPlayer::set_targetMaterialRenderer_Injected", vp_set_mat_renderer},
        {"UnityEngine.Video.VideoPlayer::set_targetMaterialProperty", vp_set_mat_prop},
        {"UnityEngine.Video.VideoPlayer::set_targetMaterialProperty_Injected", vp_set_mat_prop},
        {"UnityEngine.Video.VideoPlayer::get_targetMaterialProperty", vp_get_mat_prop},
        {"UnityEngine.Video.VideoPlayer::get_targetMaterialProperty_Injected", vp_get_mat_prop},
        {"UnityEngine.Video.VideoPlayer::set_clip", vp_set_clip},
        {"UnityEngine.Video.VideoPlayer::set_clip_Injected", vp_set_clip},
        {"UnityEngine.Video.VideoPlayer::get_clip", vp_get_clip_obj},
        {"UnityEngine.Video.VideoPlayer::get_clip_Injected", vp_get_clip_ptr},
        {"UnityEngine.Video.VideoPlayer::set_url", vp_set_url},
        {"UnityEngine.Video.VideoPlayer::set_url_Injected", vp_set_url},
        {"UnityEngine.Video.VideoPlayer::get_url", vp_get_url},
        {"UnityEngine.Video.VideoPlayer::get_url_Injected", vp_get_url},
        {"UnityEngine.Video.VideoPlayer::set_playbackSpeed", vp_set_speed},
        {"UnityEngine.Video.VideoPlayer::set_playbackSpeed_Injected", vp_set_speed},
        {"UnityEngine.Video.VideoPlayer::get_playbackSpeed", vp_get_speed},
        {"UnityEngine.Video.VideoPlayer::get_playbackSpeed_Injected", vp_get_speed},
        {"UnityEngine.Video.VideoPlayer::set_time_Injected", vp_set_time},
        {"UnityEngine.Video.VideoPlayer::get_time_Injected", vp_get_time},
        {"UnityEngine.Video.VideoPlayer::set_frame", vp_set_frame},
        {"UnityEngine.Video.VideoPlayer::set_frame_Injected", vp_set_frame},
        {"UnityEngine.Video.VideoClip::get_length", vp_get_length},
        {"UnityEngine.Video.VideoClip::get_length_Injected", vp_get_length},
        {"UnityEngine.Video.VideoClip::get_frameCount", vp_get_frame_count},
        {"UnityEngine.Video.VideoClip::get_frameCount_Injected", vp_get_frame_count},
        {"UnityEngine.Video.VideoClip::get_frameRate", vp_get_frame_rate},
        {"UnityEngine.Video.VideoClip::get_frameRate_Injected", vp_get_frame_rate},
        {"UnityEngine.Video.VideoClip::get_width", vp_get_width},
        {"UnityEngine.Video.VideoClip::get_width_Injected", vp_get_width},
        {"UnityEngine.Video.VideoClip::get_height", vp_get_height},
        {"UnityEngine.Video.VideoClip::get_height_Injected", vp_get_height},
        {"UnityEngine.Video.VideoClip::get_audioTrackCount", vp_get_audio_track_count},
        {"UnityEngine.Video.VideoClip::get_audioTrackCount_Injected", vp_get_audio_track_count},
        {"UnityEngine.Video.VideoClip::get_originalPath", vc_get_orig_path},
        {"UnityEngine.Video.VideoClip::get_originalPath_Injected", vc_get_orig_path},
        {"UnityEngine.Video.VideoClip::GetAudioChannelCount", vc_get_audio_ch},
        {"UnityEngine.Video.VideoClip::GetAudioChannelCount_Injected", vc_get_audio_ch},
        {"UnityEngine.Video.VideoClip::GetAudioSampleRate", vc_get_audio_sr},
        {"UnityEngine.Video.VideoClip::GetAudioSampleRate_Injected", vc_get_audio_sr},
        {"UnityEngine.Video.VideoClip::get_pixelAspectRatioNumerator", vc_get_par_num},
        {"UnityEngine.Video.VideoClip::get_pixelAspectRatioNumerator_Injected", vc_get_par_num},
        {"UnityEngine.Video.VideoClip::get_pixelAspectRatioDenominator", vc_get_par_den},
        {"UnityEngine.Video.VideoClip::get_pixelAspectRatioDenominator_Injected", vc_get_par_den},
        {"UnityEngine.Video.VideoClip::get_sRGB", vc_get_srgb},
        {"UnityEngine.Video.VideoClip::get_sRGB_Injected", vc_get_srgb},
        {"UnityEngine.Video.VideoPlayer::set_isLooping", vp_set_loop},
        {"UnityEngine.Video.VideoPlayer::get_isLooping", vp_get_loop},
        {"UnityEngine.Video.VideoPlayer::set_time", vp_set_time},
        {"UnityEngine.Video.VideoPlayer::get_time", vp_get_time},
        {"UnityEngine.Video.VideoPlayer::get_frame", vp_get_frame},
        {"UnityEngine.Video.VideoPlayer::get_length", vp_get_length},
        {"UnityEngine.Video.VideoPlayer::get_frameCount", vp_get_frame_count},
        {"UnityEngine.Video.VideoPlayer::get_frameRate", vp_get_frame_rate},
        {"UnityEngine.Video.VideoPlayer::get_width", vp_get_width},
        {"UnityEngine.Video.VideoPlayer::get_height", vp_get_height},
        {"UnityEngine.Video.VideoPlayer::get_isPrepared", vp_get_prepared},
        {"UnityEngine.Video.VideoPlayer::get_isPlaying", vp_get_playing},
        {"UnityEngine.Video.VideoPlayer::get_isPaused", vp_get_paused},
        {"UnityEngine.Video.VideoPlayer::get_texture", vp_get_tex_obj},
        {"UnityEngine.Video.VideoPlayer::Stop", vp_stop},
        {"UnityEngine.Video.VideoPlayer::Prepare", vp_prepare},
        {"UnityEngine.Video.VideoPlayer::Pause", vp_pause},
        {"UnityEngine.Video.VideoPlayer::Play", vp_play},
        {"UnityEngine.Video.VideoPlayer::StepForward", vp_step_forward},
        {"UnityEngine.Video.VideoPlayer::get_frame_Injected", vp_get_frame},
        {"UnityEngine.Video.VideoPlayer::get_length_Injected", vp_get_length},
        {"UnityEngine.Video.VideoPlayer::get_frameCount_Injected", vp_get_frame_count},
        {"UnityEngine.Video.VideoPlayer::get_frameRate_Injected", vp_get_frame_rate},
        {"UnityEngine.Video.VideoPlayer::get_width_Injected", vp_get_width},
        {"UnityEngine.Video.VideoPlayer::get_height_Injected", vp_get_height},
        {"UnityEngine.Video.VideoPlayer::get_isPrepared_Injected", vp_get_prepared},
        {"UnityEngine.Video.VideoPlayer::get_isPlaying_Injected", vp_get_playing},
        {"UnityEngine.Video.VideoPlayer::get_isPaused_Injected", vp_get_paused},
        {"UnityEngine.Video.VideoPlayer::get_canSetDirectAudioVolume", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canSetDirectAudioVolume_Injected", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canSetSkipOnDrop", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canSetSkipOnDrop_Injected", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canSetTime", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canSetTime_Injected", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canSetPlaybackSpeed", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canSetPlaybackSpeed_Injected", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canStep", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_canStep_Injected", rt_true},
        {"UnityEngine.Video.VideoPlayer::get_audioTrackCount", vp_get_audio_track_count},
        {"UnityEngine.Video.VideoPlayer::get_audioTrackCount_Injected", vp_get_audio_track_count},
        {"UnityEngine.Video.VideoPlayer::get_controlledAudioTrackMaxCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 8;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Video.VideoPlayer::SetControlledAudioTrackCount", vp_set_ctrl_tracks},
        {"UnityEngine.Video.VideoPlayer::SetControlledAudioTrackCount_Injected", vp_set_ctrl_tracks},
        {"UnityEngine.Video.VideoPlayer::set_controlledAudioTrackCount", vp_set_ctrl_tracks},
        {"UnityEngine.Video.VideoPlayer::set_controlledAudioTrackCount_Injected", vp_set_ctrl_tracks},
        {"UnityEngine.Video.VideoPlayer::get_controlledAudioTrackCount", vp_get_ctrl_tracks},
        {"UnityEngine.Video.VideoPlayer::get_controlledAudioTrackCount_Injected", vp_get_ctrl_tracks},
        {"UnityEngine.Video.VideoPlayer::get_texture_Injected", vp_get_tex_ptr},
        {"UnityEngine.Video.VideoPlayer::set_sendFrameReadyEvents", vp_set_send_fr},
        {"UnityEngine.Video.VideoPlayer::set_sendFrameReadyEvents_Injected", vp_set_send_fr},
        {"UnityEngine.Video.VideoPlayer::get_sendFrameReadyEvents", vp_get_send_fr},
        {"UnityEngine.Video.VideoPlayer::get_sendFrameReadyEvents_Injected", vp_get_send_fr},
        {"UnityEngine.Video.VideoPlayer::set_timeReference_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::set_timeUpdateMode_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::set_externalReferenceTime_Injected", tr_noop},
        {"UnityEngine.Video.VideoPlayer::get_externalReferenceTime_Injected", zero_f64},
        {"UnityEngine.Video.VideoPlayer::Stop_Injected", vp_stop},
        {"UnityEngine.Video.VideoPlayer::Prepare_Injected", vp_prepare},
        {"UnityEngine.Video.VideoPlayer::Pause_Injected", vp_pause},
        {"UnityEngine.Video.VideoPlayer::Play_Injected", vp_play},
        {"UnityEngine.Video.VideoPlayer::StepForward_Injected", vp_step_forward},
        {"UnityEngine.Video.VideoPlayer::SetTargetAudioSource", vp_set_target_audio},
        {"UnityEngine.Video.VideoPlayer::SetTargetAudioSource_Injected", vp_set_target_audio},
        {"UnityEngine.Video.VideoPlayer::GetTargetAudioSource", vp_get_target_audio_obj},
        {"UnityEngine.Video.VideoPlayer::GetTargetAudioSource_Injected", vp_get_target_audio_ptr},
        {"UnityEngine.Video.VideoPlayer::SetDirectAudioVolume", vp_set_direct_vol},
        {"UnityEngine.Video.VideoPlayer::SetDirectAudioVolume_Injected", vp_set_direct_vol},
        {"UnityEngine.Video.VideoPlayer::GetDirectAudioVolume", vp_get_direct_vol},
        {"UnityEngine.Video.VideoPlayer::GetDirectAudioVolume_Injected", vp_get_direct_vol},
        {"UnityEngine.Video.VideoPlayer::SetDirectAudioMute", vp_set_direct_mute},
        {"UnityEngine.Video.VideoPlayer::SetDirectAudioMute_Injected", vp_set_direct_mute},
        {"UnityEngine.Video.VideoPlayer::GetDirectAudioMute", vp_get_direct_mute},
        {"UnityEngine.Video.VideoPlayer::GetDirectAudioMute_Injected", vp_get_direct_mute},
        {"UnityEngine.Video.VideoPlayer::EnableAudioTrack", vp_enable_audio_track},
        {"UnityEngine.Video.VideoPlayer::EnableAudioTrack_Injected", vp_enable_audio_track},
        {"UnityEngine.Video.VideoPlayer::IsAudioTrackEnabled", vp_is_audio_track_enabled},
        {"UnityEngine.Video.VideoPlayer::IsAudioTrackEnabled_Injected", vp_is_audio_track_enabled},
        {"UnityEngine.AudioSource::set_playOnAwake", tr_noop},
        {"UnityEngine.AudioSource::set_playOnAwake_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_loop", audio_set_loop},
        {"UnityEngine.AudioSource::set_loop_Injected", audio_set_loop},
        {"UnityEngine.AudioSource::get_loop", audio_get_loop},
        {"UnityEngine.AudioSource::get_loop_Injected", audio_get_loop},
        {"UnityEngine.AudioSource::set_volume", audio_set_volume},
        {"UnityEngine.AudioSource::set_volume_Injected", audio_set_volume},
        {"UnityEngine.AudioSource::get_volume", audio_get_volume},
        {"UnityEngine.AudioSource::get_volume_Injected", audio_get_volume},
        {"UnityEngine.AudioSource::set_pitch", audio_set_pitch},
        {"UnityEngine.AudioSource::set_pitch_Injected", audio_set_pitch},
        {"UnityEngine.AudioSource::get_pitch", audio_get_pitch},
        {"UnityEngine.AudioSource::SetPitch", audio_set_pitch},
        {"UnityEngine.AudioSource::SetPitch_Injected", audio_set_pitch},
        {"UnityEngine.AudioSource::GetPitch", audio_get_pitch},
        {"UnityEngine.AudioSource::GetPitch_Injected", audio_get_pitch},
        {"UnityEngine.AudioSource::set_time", audio_set_time},
        {"UnityEngine.AudioSource::set_time_Injected", audio_set_time},
        {"UnityEngine.AudioSource::get_time", audio_get_time},
        {"UnityEngine.AudioSource::get_time_Injected", audio_get_time},
        {"UnityEngine.AudioSource::set_panStereo", tr_noop},
        {"UnityEngine.AudioSource::get_panStereo", shader_zero_f32},
        {"UnityEngine.AudioSource::set_spatialBlend", tr_noop},
        {"UnityEngine.AudioSource::set_spatialBlend_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_outputAudioMixerGroup", audio_set_mixer_group},
        {"UnityEngine.AudioSource::set_outputAudioMixerGroup_Injected", audio_set_mixer_group},
        {"UnityEngine.AudioSource::get_outputAudioMixerGroup", audio_get_mixer_group_obj},
        {"UnityEngine.AudioSource::get_outputAudioMixerGroup_Injected", audio_get_mixer_group_ptr},
        {"UnityEngine.AudioSettings::get_dspTime", zero_f64},
        {"UnityEngine.AudioListener::get_volume", listener_get_volume},
        {"UnityEngine.AudioListener::set_volume", listener_set_volume},
        {"UnityEngine.AudioListener::get_pause", listener_get_pause},
        {"UnityEngine.AudioListener::set_pause", listener_set_pause},
        {"UnityEngine.AudioSource::set_clip", audio_set_clip},
        {"UnityEngine.AudioSource::set_clip_Injected", audio_set_clip},
        {"UnityEngine.AudioSource::set_resource_Injected", audio_set_clip},
        {"UnityEngine.AudioSource::set_generatorObject_Injected", audio_set_clip},
        {"UnityEngine.AudioSource::get_clip", audio_get_clip_obj},
        {"UnityEngine.AudioSource::get_resource_Injected", audio_get_clip},
        {"UnityEngine.AudioSource::get_generatorObject_Injected", audio_get_clip},
        {"UnityEngine.AudioSource::set_mute", audio_set_mute},
        {"UnityEngine.AudioSource::set_mute_Injected", audio_set_mute},
        {"UnityEngine.AudioSource::get_mute", audio_get_mute},
        {"UnityEngine.AudioSource::get_mute_Injected", audio_get_mute},
        {"UnityEngine.AudioSource::set_bypassEffects", tr_noop},
        {"UnityEngine.AudioSource::set_bypassEffects_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_bypassListenerEffects", tr_noop},
        {"UnityEngine.AudioSource::set_bypassListenerEffects_Injected", tr_noop},
        {"UnityEngine.AudioSource::set_bypassReverbZones", tr_noop},
        {"UnityEngine.AudioSource::set_bypassReverbZones_Injected", tr_noop},
        {"UnityEngine.AudioSource::Stop", audio_stop},
        {"UnityEngine.AudioSource::Stop_Injected", audio_stop},
        {"UnityEngine.AudioSource::Play", audio_play},
        {"UnityEngine.AudioSource::Play_Injected", audio_play},
        {"UnityEngine.AudioSource::PlayHelper", audio_play},
        {"UnityEngine.AudioSource::PlayHelper_Injected", audio_play},
        {"UnityEngine.AudioSource::PlayOneShotHelper", audio_play_one_shot},
        {"UnityEngine.AudioSource::PlayOneShotHelper_Injected", audio_play_one_shot},
        {"UnityEngine.AudioSource::Pause", audio_pause},
        {"UnityEngine.AudioSource::INTERNAL_CALL_Pause", audio_pause},
        {"UnityEngine.AudioSource::Pause_Injected", audio_pause},
        {"UnityEngine.AudioSource::UnPause", audio_unpause},
        {"UnityEngine.AudioSource::INTERNAL_CALL_UnPause", audio_unpause},
        {"UnityEngine.AudioSource::UnPause_Injected", audio_unpause},
        {"UnityEngine.AudioSource::get_isPlaying", audio_get_is_playing},
        {"UnityEngine.AudioSource::get_isPlaying_Injected", audio_get_is_playing},
        {"UnityEngine.AudioSource::GetOutputDataHelper", &AudioSampleOps::get_output_data},
        {"UnityEngine.AudioSource::GetOutputDataHelper_Injected", &AudioSampleOps::get_output_data},
        {"UnityEngine.AudioSource::GetSpectrumDataHelper", &AudioSampleOps::get_spectrum_data},
        {"UnityEngine.AudioSource::GetSpectrumDataHelper_Injected",
         &AudioSampleOps::get_spectrum_data},
        {"UnityEngine.AudioClip::Construct_Internal", clip_construct_internal},
        {"UnityEngine.AudioClip::Init_Internal", clip_create_user_sound},
        {"UnityEngine.AudioClip::CreateUserSound", clip_create_user_sound},
        {"UnityEngine.AudioClip::SetData", &AudioSampleOps::clip_set_data},
        {"UnityEngine.AudioClip::GetData", &AudioSampleOps::clip_get_data},
        {"UnityEngine.AudioClip::GetName", &UnityObjectBridge::icall_obj_get_name_str},
        {"UnityEngine.AudioClip::GetName_Injected", &UnityObjectBridge::icall_obj_get_name},
        {"UnityEngine.AudioClip::get_length", clip_get_length},
        {"UnityEngine.AudioClip::get_length_Injected", clip_get_length},
        {"UnityEngine.AudioClip::get_samples", clip_get_samples},
        {"UnityEngine.AudioClip::get_samples_Injected", clip_get_samples},
        {"UnityEngine.AudioClip::get_channels", clip_get_channels},
        {"UnityEngine.AudioClip::get_channels_Injected", clip_get_channels},
        {"UnityEngine.AudioClip::get_frequency", clip_get_frequency},
        {"UnityEngine.AudioClip::get_frequency_Injected", clip_get_frequency},
        {"UnityEngine.AudioClip::get_isReadyToPlay", rt_true},
        {"UnityEngine.AudioClip::get_isReadyToPlay_Injected", rt_true},
        {"UnityEngine.AudioClip::get_loadState", clip_load_state},
        {"UnityEngine.AudioClip::get_loadState_Injected", clip_load_state},
        {"UnityEngine.AudioClip::LoadAudioData", rt_true},
        {"UnityEngine.AudioClip::LoadAudioData_Injected", rt_true},
        {"UnityEngine.AudioClip::UnloadAudioData", rt_true},
        {"UnityEngine.AudioClip::UnloadAudioData_Injected", rt_true},
        {"UnityEngine.AudioClip::get_preloadAudioData", rt_true},
        {"UnityEngine.AudioClip::get_preloadAudioData_Injected", rt_true},
        {"UnityEngine.AudioClip::get_loadInBackground", rt_false},
        {"UnityEngine.AudioClip::get_loadInBackground_Injected", rt_false},
        {"UnityEngine.AudioClip::get_loadType", zero_i32},
        {"UnityEngine.AudioClip::get_loadType_Injected", zero_i32},
        {"UnityEngine.AudioClip::get_ambisonic", rt_false},
        {"UnityEngine.AudioClip::get_ambisonic_Injected", rt_false},
        {"UnityEngine.AnimationCurve::Internal_Create", anim_curve_create},
        {"UnityEngine.AnimationCurve::Internal_Create_Injected", anim_curve_create},
        {"UnityEngine.AnimationCurve::Internal_Destroy", anim_curve_destroy},
        {"UnityEngine.AnimationCurve::Evaluate", anim_curve_eval},
        {"UnityEngine.AnimationCurve::Evaluate_Injected", anim_curve_eval},
        {"UnityEngine.AnimationCurve::AddKey", anim_curve_add_key_fv},
        {"UnityEngine.AnimationCurve::AddKey_Injected", anim_curve_add_key_fv},
        {"UnityEngine.AnimationCurve::AddKey_Internal", anim_curve_add_key_kf},
        {"UnityEngine.AnimationCurve::AddKey_Internal_Injected", anim_curve_add_key_kf},
        {"UnityEngine.AnimationCurve::get_length", anim_curve_len},
        {"UnityEngine.AnimationCurve::get_length_Injected", anim_curve_len},
        {"UnityEngine.AnimationCurve::GetKey", anim_curve_get_key},
        {"UnityEngine.AnimationCurve::GetKey_Injected", anim_curve_get_key},
        {"UnityEngine.AnimationCurve::MoveKey", anim_curve_move_key},
        {"UnityEngine.AnimationCurve::MoveKey_Injected", anim_curve_move_key},
        {"UnityEngine.AnimationCurve::RemoveKey", anim_curve_remove_key},
        {"UnityEngine.AnimationCurve::RemoveKey_Injected", anim_curve_remove_key},
        {"UnityEngine.AnimationCurve::ClearKeys", anim_curve_clear_keys},
        {"UnityEngine.AnimationCurve::ClearKeys_Injected", anim_curve_clear_keys},
        {"UnityEngine.AnimationCurve::get_keys", anim_curve_get_keys_obj},
        {"UnityEngine.AnimationCurve::get_keys_Injected", anim_curve_get_keys},
        {"UnityEngine.AnimationCurve::set_keys", anim_curve_set_keys_span},
        {"UnityEngine.AnimationCurve::set_keys_Injected", anim_curve_set_keys_span},
        {"UnityEngine.AnimationCurve::SmoothTangents_Injected", tr_noop},
        {"UnityEngine.AnimationCurve::SmoothTangents", tr_noop},
        {"UnityEngine.AnimationCurve::SetKeys", anim_curve_set_keys_span},
        {"UnityEngine.AnimationCurve::SetKeys_Injected", anim_curve_set_keys_span},
        {"UnityEngine.AnimationCurve::SetKeysWithSpan_Injected", anim_curve_set_keys_span},
        {"UnityEngine.AnimationCurve::set_postWrapMode", anim_curve_set_post_wrap},
        {"UnityEngine.AnimationCurve::set_postWrapMode_Injected", anim_curve_set_post_wrap},
        {"UnityEngine.AnimationCurve::set_preWrapMode", anim_curve_set_pre_wrap},
        {"UnityEngine.AnimationCurve::set_preWrapMode_Injected", anim_curve_set_pre_wrap},
        {"UnityEngine.AnimationCurve::get_postWrapMode", anim_curve_get_post_wrap},
        {"UnityEngine.AnimationCurve::get_postWrapMode_Injected", anim_curve_get_post_wrap},
        {"UnityEngine.AnimationCurve::get_preWrapMode", anim_curve_get_pre_wrap},
        {"UnityEngine.AnimationCurve::get_preWrapMode_Injected", anim_curve_get_pre_wrap},
        {"UnityEngine.Animator::StringToHash", anim_string_to_hash},
        {"UnityEngine.Animator::StringToHash_Injected", anim_string_to_hash},
        {"UnityEngine.Animator::get_runtimeAnimatorController", anim_get_controller_obj},
        {"UnityEngine.Animator::get_runtimeAnimatorController_Injected", anim_get_controller},
        {"UnityEngine.Animator::GetBehaviours", anim_get_behaviours},
        {"UnityEngine.Animator::GetBehaviours_Injected", anim_get_behaviours},
        {"UnityEngine.Animator::InternalGetBehaviours", anim_get_behaviours},
        {"UnityEngine.Animator::InternalGetBehaviours_Injected", anim_get_behaviours},
        {"UnityEngine.Animator::get_layerCount", anim_get_layer_count},
        {"UnityEngine.Animator::get_layerCount_Injected", anim_get_layer_count},
        {"UnityEngine.Animator::GetLayerWeight", anim_get_layer_weight},
        {"UnityEngine.Animator::GetLayerWeight_Injected", anim_get_layer_weight},
        {"UnityEngine.Animator::GetCurrentAnimatorClipInfo", anim_get_clip_info},
        {"UnityEngine.Animator::GetCurrentAnimatorClipInfo_Injected", anim_get_clip_info},
        {"UnityEngine.Animator::GetNextAnimatorClipInfo", anim_get_clip_info},
        {"UnityEngine.Animator::GetNextAnimatorClipInfo_Injected", anim_get_clip_info},
        {"UnityEngine.Animator::GetAnimatorStateInfo", anim_get_state_info},
        {"UnityEngine.Animator::GetAnimatorStateInfo_Injected", anim_get_state_info},
        {"UnityEngine.Animator::GetCurrentAnimatorStateInfo", anim_get_state_info_ret},
        {"UnityEngine.Animator::GetCurrentAnimatorStateInfo_Injected", anim_get_state_info_ret},
        {"UnityEngine.Animator::GetNextAnimatorStateInfo", anim_get_state_info_ret},
        {"UnityEngine.Animator::GetNextAnimatorStateInfo_Injected", anim_get_state_info_ret},
        {"UnityEngine.Animations.AnimatorControllerPlayable::GetCurrentAnimatorClipInfoInternal",
         anim_get_clip_info},
        {"UnityEngine.Animations.AnimatorControllerPlayable::GetNextAnimatorClipInfoInternal",
         anim_get_clip_info},
        {"UnityEngine.Animations.AnimatorControllerPlayable::GetAnimatorClipInfoInternal",
         anim_get_clip_info},
        {"UnityEngine.Animator::HasState", rt_true},
        {"UnityEngine.Animator::HasState_Injected", rt_true},
        {"UnityEngine.Animator::IsInTransition", rt_false},
        {"UnityEngine.Animator::IsInTransition_Injected", rt_false},
        {"UnityEngine.Animator::SetBoolString", &AnimStateOps::set_bool},
        {"UnityEngine.Animator::SetBoolString_Injected", &AnimStateOps::set_bool},
        {"UnityEngine.Animator::SetBoolID", &AnimStateOps::set_bool},
        {"UnityEngine.Animator::SetBoolID_Injected", &AnimStateOps::set_bool},
        {"UnityEngine.Animator::GetBoolString", &AnimStateOps::get_bool},
        {"UnityEngine.Animator::GetBoolString_Injected", &AnimStateOps::get_bool},
        {"UnityEngine.Animator::GetBoolID", &AnimStateOps::get_bool},
        {"UnityEngine.Animator::GetBoolID_Injected", &AnimStateOps::get_bool},
        {"UnityEngine.Animator::SetFloatString", &AnimStateOps::set_float},
        {"UnityEngine.Animator::SetFloatString_Injected", &AnimStateOps::set_float},
        {"UnityEngine.Animator::SetFloatStringDamp", &AnimStateOps::set_float},
        {"UnityEngine.Animator::SetFloatStringDamp_Injected", &AnimStateOps::set_float},
        {"UnityEngine.Animator::SetFloatID", &AnimStateOps::set_float},
        {"UnityEngine.Animator::SetFloatID_Injected", &AnimStateOps::set_float},
        {"UnityEngine.Animator::SetFloatIDDamp", &AnimStateOps::set_float},
        {"UnityEngine.Animator::SetFloatIDDamp_Injected", &AnimStateOps::set_float},
        {"UnityEngine.Animator::GetFloatString", &AnimStateOps::get_float},
        {"UnityEngine.Animator::GetFloatString_Injected", &AnimStateOps::get_float},
        {"UnityEngine.Animator::GetFloatID", &AnimStateOps::get_float},
        {"UnityEngine.Animator::GetFloatID_Injected", &AnimStateOps::get_float},
        {"UnityEngine.Animator::SetIntegerString", &AnimStateOps::set_int},
        {"UnityEngine.Animator::SetIntegerString_Injected", &AnimStateOps::set_int},
        {"UnityEngine.Animator::SetIntegerID", &AnimStateOps::set_int},
        {"UnityEngine.Animator::SetIntegerID_Injected", &AnimStateOps::set_int},
        {"UnityEngine.Animator::GetIntegerString", &AnimStateOps::get_int},
        {"UnityEngine.Animator::GetIntegerString_Injected", &AnimStateOps::get_int},
        {"UnityEngine.Animator::GetIntegerID", &AnimStateOps::get_int},
        {"UnityEngine.Animator::GetIntegerID_Injected", &AnimStateOps::get_int},
        {"UnityEngine.Animator::SetTriggerString", &AnimStateOps::set_trigger},
        {"UnityEngine.Animator::SetTriggerString_Injected", &AnimStateOps::set_trigger},
        {"UnityEngine.Animator::SetTriggerID", &AnimStateOps::set_trigger},
        {"UnityEngine.Animator::SetTriggerID_Injected", &AnimStateOps::set_trigger},
        {"UnityEngine.Animator::ResetTriggerString", &AnimStateOps::reset_trigger},
        {"UnityEngine.Animator::ResetTriggerString_Injected", &AnimStateOps::reset_trigger},
        {"UnityEngine.Animator::ResetTriggerID", &AnimStateOps::reset_trigger},
        {"UnityEngine.Animator::ResetTriggerID_Injected", &AnimStateOps::reset_trigger},
        {"UnityEngine.Animator::Play", &AnimStateOps::play_norm},
        {"UnityEngine.Animator::Play_Injected", &AnimStateOps::play_norm},
        {"UnityEngine.Animator::PlayInFixedTime", &AnimStateOps::play_fixed},
        {"UnityEngine.Animator::PlayInFixedTime_Injected", &AnimStateOps::play_fixed},
        {"UnityEngine.Animator::CrossFade", &AnimStateOps::cross_fade},
        {"UnityEngine.Animator::CrossFade_Injected", &AnimStateOps::cross_fade},
        {"UnityEngine.Animator::CrossFadeInFixedTime", &AnimStateOps::cross_fade_fixed},
        {"UnityEngine.Animator::CrossFadeInFixedTime_Injected", &AnimStateOps::cross_fade_fixed},
        {"UnityEngine.Animator::SetLayerWeight", &AnimStateOps::set_layer_weight},
        {"UnityEngine.Animator::SetLayerWeight_Injected", &AnimStateOps::set_layer_weight},
        {"UnityEngine.Animator::set_speed", &AnimStateOps::set_speed},
        {"UnityEngine.Animator::set_speed_Injected", &AnimStateOps::set_speed},
        {"UnityEngine.Animator::get_speed", &AnimStateOps::get_speed},
        {"UnityEngine.Animator::get_speed_Injected", &AnimStateOps::get_speed},
        {"UnityEngine.Animator::Update", &AnimStateOps::update_now},
        {"UnityEngine.Animator::Update_Injected", &AnimStateOps::update_now},
        {"UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr",
         anim_clip_info_resolve_obj},
        {"UnityEngine.AnimatorClipInfo::InstanceIDToAnimationClipPPtr_Injected",
         anim_clip_info_resolve},
        {"UnityEngine.Audio.AudioMixerGroup::get_audioMixer", mixer_group_get_mixer_obj},
        {"UnityEngine.Audio.AudioMixerGroup::get_audioMixer_Injected", mixer_group_get_mixer_ptr},
        {"UnityEngine.AnimationClip::Internal_CreateAnimationClip", anim_clip_create},
        {"UnityEngine.AnimationClip::Internal_CreateAnimationClip_Injected", anim_clip_create},
        {"UnityEngine.AnimationClip::set_legacy", tr_noop},
        {"UnityEngine.AnimationClip::set_legacy_Injected", tr_noop},
        {"UnityEngine.AnimationClip::get_legacy", rt_true},
        {"UnityEngine.AnimationClip::get_legacy_Injected", rt_true},
        {"UnityEngine.AnimationClip::set_wrapMode", tr_noop},
        {"UnityEngine.AnimationClip::set_wrapMode_Injected", tr_noop},
        {"UnityEngine.AnimationClip::get_wrapMode", cam_zero_i32},
        {"UnityEngine.AnimationClip::get_wrapMode_Injected", cam_zero_i32},
        {"UnityEngine.AnimationClip::get_length", anim_clip_get_length},
        {"UnityEngine.AnimationClip::get_length_Injected", anim_clip_get_length},
        {"UnityEngine.AnimationClip::GetEventsInternal", anim_clip_get_events},
        {"UnityEngine.AnimationClip::GetEventsInternal_Injected", anim_clip_get_events},
        {"UnityEngine.AnimationClip::get_events", anim_clip_get_events},
        {"UnityEngine.AnimationClip::get_events_Injected", anim_clip_get_events},
        {"UnityEngine.AnimationClip::SetCurve", tr_noop},
        {"UnityEngine.AnimationClip::SetCurve_Injected", tr_noop},
        {"UnityEngine.AnimationClip::EnsureQuaternionContinuity", tr_noop},
        {"UnityEngine.AnimationClip::EnsureQuaternionContinuity_Injected", tr_noop},
        {"UnityEngine.AnimationClip::ClearCurves", tr_noop},
        {"UnityEngine.AnimationClip::ClearCurves_Injected", tr_noop},
        // UnityEngine.Playables.PlayableDirector / PlayableGraph / PlayableHandle icalls.
        {"UnityEngine.Playables.PlayableDirector::GetGraphHandle",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 struct GraphLayout { void* handle; uint32_t version; uint32_t pad; } g{
                     static_cast<void*>(n), n ? std::max(1u, n->pd_graph_version) : 0u, 0u};
                 std::memcpy(argv[1].as.ptr, &g, sizeof(g));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 struct GraphLayout { void* handle; uint32_t version; uint32_t pad; } g{
                     static_cast<void*>(n), n ? std::max(1u, n->pd_graph_version) : 0u, 0u};
                 std::memcpy(argv[1].as.ptr, &g, sizeof(g));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetPlayState",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->pd_state : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetPlayState_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->pd_state : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Play",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 1;
                 n->pd_done = false;
                 n->pd_time = n->pd_initial_time;
                 n->pd_prev_time = n->pd_initial_time;
                 n->pd_evaluated_initial = true;
                 if (auto rtit = self->pd_runtime_.find(n); rtit != self->pd_runtime_.end()) {
                     rtit->second.audio_clips_triggered.clear();
                 }
                 if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                 const auto b_it = self->pd_scene_bindings_.find(n);
                 const size_t b_cnt = (b_it != self->pd_scene_bindings_.end()) ? b_it->second.size() : 0u;
                 const auto e_it = self->pd_exposed_references_.find(n);
                 const size_t e_cnt = (e_it != self->pd_exposed_references_.end()) ? e_it->second.size() : 0u;
                 log_message(LogLevel::Info,
                             "[PD] play " + (n->owner_go ? n->owner_go->name_utf8 : n->name_utf8) +
                                 " dur=" + std::to_string(n->pd_duration) +
                                 " bindings=" + std::to_string(b_cnt) +
                                 " exposed=" + std::to_string(e_cnt));
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Play_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 1;
                 n->pd_done = false;
                 n->pd_time = n->pd_initial_time;
                 n->pd_prev_time = n->pd_initial_time;
                 n->pd_evaluated_initial = true;
                 if (auto rtit = self->pd_runtime_.find(n); rtit != self->pd_runtime_.end()) {
                     rtit->second.audio_clips_triggered.clear();
                 }
                 if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                 const auto b_it = self->pd_scene_bindings_.find(n);
                 const size_t b_cnt = (b_it != self->pd_scene_bindings_.end()) ? b_it->second.size() : 0u;
                 const auto e_it = self->pd_exposed_references_.find(n);
                 const size_t e_cnt = (e_it != self->pd_exposed_references_.end()) ? e_it->second.size() : 0u;
                 log_message(LogLevel::Info,
                             "[PD] play " + (n->owner_go ? n->owner_go->name_utf8 : n->name_utf8) +
                                 " dur=" + std::to_string(n->pd_duration) +
                                 " bindings=" + std::to_string(b_cnt) +
                                 " exposed=" + std::to_string(e_cnt));
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::PlayOnFrame_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 1;
                 n->pd_done = false;
                 n->pd_time = n->pd_initial_time;
                 n->pd_prev_time = n->pd_initial_time;
                 n->pd_evaluated_initial = true;
                 if (auto rtit = self->pd_runtime_.find(n); rtit != self->pd_runtime_.end()) {
                     rtit->second.audio_clips_triggered.clear();
                 }
                 if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Stop",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 0;
                 n->pd_done = true;
                 n->pd_time = 0.0;
                 n->pd_evaluated_initial = false;
                 if (auto rtit = self->pd_runtime_.find(n); rtit != self->pd_runtime_.end()) {
                     rtit->second.audio_clips_triggered.clear();
                 }
                 self->apply_playable_director_post_playback(h, n);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Stop_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 0;
                 n->pd_done = true;
                 n->pd_time = 0.0;
                 n->pd_evaluated_initial = false;
                 if (auto rtit = self->pd_runtime_.find(n); rtit != self->pd_runtime_.end()) {
                     rtit->second.audio_clips_triggered.clear();
                 }
                 self->apply_playable_director_post_playback(h, n);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Pause",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Pause_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Resume",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 1;
                 n->pd_done = false;
                 if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Resume_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_state = 1;
                 n->pd_done = false;
                 if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Evaluate",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Evaluate_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::DeferredEvaluate",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::DeferredEvaluate_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 self->evaluate_playable_director(h, n, n->pd_time);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::RebuildGraph", tr_noop},
        {"UnityEngine.Playables.PlayableDirector::RebuildGraph_Injected", tr_noop},
        {"UnityEngine.Playables.PlayableDirector::RebindPlayableGraphOutputs", tr_noop},
        {"UnityEngine.Playables.PlayableDirector::RebindPlayableGraphOutputs_Injected", tr_noop},
        {"UnityEngine.Playables.PlayableDirector::get_time",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = n ? n->pd_time : 0.0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::get_time_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = n ? n->pd_time : 0.0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::set_time",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_prev_time = n->pd_time;
                 n->pd_time = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::set_time_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_prev_time = n->pd_time;
                 n->pd_time = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::get_initialTime",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = n ? n->pd_initial_time : 0.0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::get_initialTime_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = n ? n->pd_initial_time : 0.0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::set_initialTime",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_initial_time = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::set_initialTime_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_initial_time = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::get_duration",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = n ? self->resolve_playable_director_duration(h, n) : 0.25; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::get_duration_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             auto* n = (self && h && argc >= 1) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = n ? self->resolve_playable_director_duration(h, n) : 0.25; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetWrapMode",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->pd_wrap_mode : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetWrapMode_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->pd_wrap_mode : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::SetWrapMode",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_wrap_mode = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::SetWrapMode_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_wrap_mode = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetPlayOnAwake",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = (!n || n->pd_play_on_awake) ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetPlayOnAwake_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = (!n || n->pd_play_on_awake) ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::SetPlayOnAwake",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_play_on_awake = (argv[1].as.b != 0);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::SetPlayOnAwake_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_play_on_awake = (argv[1].as.b != 0);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::get_timeUpdateMode",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->pd_time_update_mode : 1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::get_timeUpdateMode_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = n ? n->pd_time_update_mode : 1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::set_timeUpdateMode",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_time_update_mode = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::set_timeUpdateMode_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_time_update_mode = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Internal_GetPlayableAsset",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_OBJECT; out_res->as.obj = PROSCENIA_VM_HANDLE_NULL; }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (n && n->pd_playable_asset && n->pd_playable_asset->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res && h->vtable->resolve_handle) {
                 proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                 if (h->vtable->resolve_handle(h, n->pd_playable_asset->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                     out_res->as.obj = obj;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Internal_GetPlayableAsset_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = nullptr; }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n = (self && h && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (n && n->pd_playable_asset && n->pd_playable_asset->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res && h->vtable->get_gc_handle_intptr) {
                 void* gc_ptr = nullptr;
                 if (h->vtable->get_gc_handle_intptr(h, n->pd_playable_asset->gc_handle, &gc_ptr) == PROSCENIA_SCRIPT_OK) {
                     out_res->as.ptr = gc_ptr;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Internal_SetPlayableAsset",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_playable_asset = self->find_native_mut(extract_native_ptr(h, argv[1]));
                 n->pd_duration = 0.0;
                 n->pd_evaluated_initial = false;
                 self->pd_runtime_.erase(n);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::Internal_SetPlayableAsset_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (auto* n = (self && h && argc >= 2) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr) {
                 n->pd_playable_asset = self->find_native_mut(extract_native_ptr(h, argv[1]));
                 n->pd_duration = 0.0;
                 n->pd_evaluated_initial = false;
                 self->pd_runtime_.erase(n);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetGenericBinding",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_OBJECT; out_res->as.obj = PROSCENIA_VM_HANDLE_NULL; }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const auto* key = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[1])) : nullptr;
             if (pd && key && out_res && h->vtable->resolve_handle) {
                 if (auto it = self->pd_scene_bindings_.find(pd); it != self->pd_scene_bindings_.end()) {
                     for (const auto& b : it->second) {
                         if (b.key == key && b.value && !b.value->destroyed &&
                             b.value->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                             proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                             if (h->vtable->resolve_handle(h, b.value->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                                 out_res->as.obj = obj;
                             }
                             break;
                         }
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetGenericBinding_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = nullptr; }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const auto* key = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[1])) : nullptr;
             if (pd && key && out_res && h->vtable->get_gc_handle_intptr) {
                 if (auto it = self->pd_scene_bindings_.find(pd); it != self->pd_scene_bindings_.end()) {
                     for (const auto& b : it->second) {
                         if (b.key == key && b.value && !b.value->destroyed &&
                             b.value->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                             void* gc_ptr = nullptr;
                             if (h->vtable->get_gc_handle_intptr(h, b.value->gc_handle, &gc_ptr) == PROSCENIA_SCRIPT_OK) {
                                 out_res->as.ptr = gc_ptr;
                             }
                             break;
                         }
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::SetGenericBinding",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             auto* pd = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
             auto* key = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[1])) : nullptr;
             auto* val = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[2])) : nullptr;
             if (pd && key) {
                 auto& vec = self->pd_scene_bindings_[pd];
                 bool updated = false;
                 for (auto& b : vec) {
                     if (b.key == key) { b.value = val; updated = true; break; }
                 }
                 if (!updated) vec.push_back(UnityObjectBridge::DirectorSceneBinding{key, val});
                 self->pd_runtime_.erase(pd);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::SetGenericBinding_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             auto* pd = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
             auto* key = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[1])) : nullptr;
             auto* val = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[2])) : nullptr;
             if (pd && key) {
                 auto& vec = self->pd_scene_bindings_[pd];
                 bool updated = false;
                 for (auto& b : vec) {
                     if (b.key == key) { b.value = val; updated = true; break; }
                 }
                 if (!updated) vec.push_back(UnityObjectBridge::DirectorSceneBinding{key, val});
                 self->pd_runtime_.erase(pd);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::ClearGenericBinding",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const auto* key = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[1])) : nullptr;
             if (pd && key) {
                 if (auto it = self->pd_scene_bindings_.find(pd); it != self->pd_scene_bindings_.end()) {
                     auto& vec = it->second;
                     vec.erase(std::remove_if(vec.begin(), vec.end(),
                                              [key](const auto& b) { return b.key == key; }),
                               vec.end());
                 }
                 self->pd_runtime_.erase(pd);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::ClearGenericBinding_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const auto* key = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[1])) : nullptr;
             if (pd && key) {
                 if (auto it = self->pd_scene_bindings_.find(pd); it != self->pd_scene_bindings_.end()) {
                     auto& vec = it->second;
                     vec.erase(std::remove_if(vec.begin(), vec.end(),
                                              [key](const auto& b) { return b.key == key; }),
                               vec.end());
                 }
                 self->pd_runtime_.erase(pd);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::HasGenericBinding",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const auto* key = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[1])) : nullptr;
             bool has = false;
             if (pd && key) {
                 if (auto it = self->pd_scene_bindings_.find(pd); it != self->pd_scene_bindings_.end()) {
                     for (const auto& b : it->second) {
                         if (b.key == key && b.value && !b.value->destroyed) { has = true; break; }
                     }
                 }
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = has ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::HasGenericBinding_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const auto* key = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[1])) : nullptr;
             bool has = false;
             if (pd && key) {
                 if (auto it = self->pd_scene_bindings_.find(pd); it != self->pd_scene_bindings_.end()) {
                     for (const auto& b : it->second) {
                         if (b.key == key && b.value && !b.value->destroyed) { has = true; break; }
                     }
                 }
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = has ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetReferenceValue",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_OBJECT; out_res->as.obj = PROSCENIA_VM_HANDLE_NULL; }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool found = false;
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             int32_t id = 0;
             if (argc >= 2) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(&id, argv[1].as.ptr, sizeof(id));
                 } else if (argv[1].kind == PROSCENIA_VAL_I32) {
                     id = argv[1].as.i32;
                 } else if (argv[1].kind == PROSCENIA_VAL_U64) {
                     id = static_cast<int32_t>(argv[1].as.u64);
                 } else if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                            argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
                            h->vtable->get_field_bytes) {
                     size_t got = 0u;
                     (void)h->vtable->get_field_bytes(h, argv[1].as.obj, "id", &id, sizeof(id), &got);
                 }
             }
             if (pd && id != 0) {
                 if (auto it = self->pd_exposed_references_.find(pd);
                     it != self->pd_exposed_references_.end()) {
                     for (const auto& er : it->second) {
                         if (er.id == id) {
                             found = true;
                             if (er.value && !er.value->destroyed &&
                                 er.value->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res &&
                                 h->vtable->resolve_handle) {
                                 proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                                 if (h->vtable->resolve_handle(h, er.value->gc_handle, &obj) ==
                                     PROSCENIA_SCRIPT_OK) {
                                     out_res->as.obj = obj;
                                 }
                             }
                             break;
                         }
                     }
                 }
             }
             if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 const uint8_t b = found ? 1u : 0u;
                 std::memcpy(argv[2].as.ptr, &b, sizeof(b));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::GetReferenceValue_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_PTR; out_res->as.ptr = nullptr; }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool found = false;
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             int32_t id = 0;
             if (argc >= 2) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(&id, argv[1].as.ptr, sizeof(id));
                 } else if (argv[1].kind == PROSCENIA_VAL_I32) {
                     id = argv[1].as.i32;
                 } else if (argv[1].kind == PROSCENIA_VAL_U64) {
                     id = static_cast<int32_t>(argv[1].as.u64);
                 }
             }
             if (pd && id != 0) {
                 if (auto it = self->pd_exposed_references_.find(pd);
                     it != self->pd_exposed_references_.end()) {
                     for (const auto& er : it->second) {
                         if (er.id == id) {
                             found = true;
                             if (er.value && !er.value->destroyed &&
                                 er.value->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res &&
                                 h->vtable->get_gc_handle_intptr) {
                                 void* gc_ptr = nullptr;
                                 if (h->vtable->get_gc_handle_intptr(h, er.value->gc_handle,
                                                                     &gc_ptr) ==
                                     PROSCENIA_SCRIPT_OK) {
                                     out_res->as.ptr = gc_ptr;
                                 }
                             }
                             break;
                         }
                     }
                 }
             }
             if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 const uint8_t b = found ? 1u : 0u;
                 std::memcpy(argv[2].as.ptr, &b, sizeof(b));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::SetReferenceValue",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             auto* pd = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
             int32_t id = 0;
             if (argc >= 3) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) std::memcpy(&id, argv[1].as.ptr, sizeof(id));
                 else if (argv[1].kind == PROSCENIA_VAL_I32) id = argv[1].as.i32;
             }
             auto* val = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[2])) : nullptr;
             if (pd && id != 0) {
                 auto& vec = self->pd_exposed_references_[pd];
                 bool updated = false;
                 for (auto& er : vec) {
                     if (er.id == id) { er.value = val; updated = true; break; }
                 }
                 if (!updated) vec.push_back(UnityObjectBridge::DirectorExposedReference{id, val});
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::SetReferenceValue_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             auto* pd = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[0])) : nullptr;
             int32_t id = 0;
             if (argc >= 3) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) std::memcpy(&id, argv[1].as.ptr, sizeof(id));
                 else if (argv[1].kind == PROSCENIA_VAL_I32) id = argv[1].as.i32;
             }
             auto* val = (self && h && argc >= 3) ? self->find_native_mut(extract_native_ptr(h, argv[2])) : nullptr;
             if (pd && id != 0) {
                 auto& vec = self->pd_exposed_references_[pd];
                 bool updated = false;
                 for (auto& er : vec) {
                     if (er.id == id) { er.value = val; updated = true; break; }
                 }
                 if (!updated) vec.push_back(UnityObjectBridge::DirectorExposedReference{id, val});
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::ClearReferenceValue",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             int32_t id = 0;
             if (argc >= 2) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) std::memcpy(&id, argv[1].as.ptr, sizeof(id));
                 else if (argv[1].kind == PROSCENIA_VAL_I32) id = argv[1].as.i32;
             }
             if (pd && id != 0) {
                 if (auto it = self->pd_exposed_references_.find(pd);
                     it != self->pd_exposed_references_.end()) {
                     auto& vec = it->second;
                     vec.erase(std::remove_if(vec.begin(), vec.end(),
                                              [id](const auto& er) { return er.id == id; }),
                               vec.end());
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableDirector::ClearReferenceValue_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* pd = (self && h && argc >= 2) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             int32_t id = 0;
             if (argc >= 2) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) std::memcpy(&id, argv[1].as.ptr, sizeof(id));
                 else if (argv[1].kind == PROSCENIA_VAL_I32) id = argv[1].as.i32;
             }
             if (pd && id != 0) {
                 if (auto it = self->pd_exposed_references_.find(pd);
                     it != self->pd_exposed_references_.end()) {
                     auto& vec = it->second;
                     vec.erase(std::remove_if(vec.begin(), vec.end(),
                                              [id](const auto& er) { return er.id == id; }),
                               vec.end());
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.PropertyNameUtils::PropertyNameFromString",
         [](void*, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             std::string s;
             if (argc >= 1) {
                 s = uwr_read_span_or_str(argv[0]);
                 if (s.empty() && argv[0].kind == PROSCENIA_VAL_OBJECT &&
                     argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                     s = read_managed_string_utf8(h, argv[0].as.obj);
                 }
             }
             const int32_t id = s.empty() ? 0 : static_cast<int32_t>(unity_crc32(s));
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &id, sizeof(id));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = id;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.PropertyNameUtils::PropertyNameFromString_Injected",
         [](void*, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             std::string s;
             if (argc >= 1) {
                 s = uwr_read_span_or_str(argv[0]);
                 if (s.empty() && argv[0].kind == PROSCENIA_VAL_OBJECT &&
                     argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                     s = read_managed_string_utf8(h, argv[0].as.obj);
                 }
             }
             const int32_t id = s.empty() ? 0 : static_cast<int32_t>(unity_crc32(s));
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &id, sizeof(id));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = id;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        // UnityEngine.Playables.PlayableGraph icalls (both plain and _Injected).
        {"UnityEngine.Playables.PlayableGraph::IsValid",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool ok = false;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 uint32_t ver = 0u;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 std::memcpy(&ver, static_cast<const uint8_t*>(argv[0].as.ptr) + sizeof(handle), sizeof(ver));
                 ok = (handle != nullptr && ver != 0u && self->find_native(handle) != nullptr);
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = ok ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::IsValid_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool ok = false;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 uint32_t ver = 0u;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 std::memcpy(&ver, static_cast<const uint8_t*>(argv[0].as.ptr) + sizeof(handle), sizeof(ver));
                 ok = (handle != nullptr && ver != 0u && self->find_native(handle) != nullptr);
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = ok ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::IsPlaying",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool playing = false;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) playing = (n->pd_state == 1);
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = playing ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::IsPlaying_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool playing = false;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) playing = (n->pd_state == 1);
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = playing ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::IsDone",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool done = true;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) done = n->pd_done || (n->pd_state == 0);
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = done ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::IsDone_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool done = true;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) done = n->pd_done || (n->pd_state == 0);
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = done ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::Play",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_state = 1;
                     n->pd_done = false;
                     if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                     self->evaluate_playable_director(h, n, n->pd_time);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::Play_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_state = 1;
                     n->pd_done = false;
                     if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                     self->evaluate_playable_director(h, n, n->pd_time);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::Stop",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_state = 0;
                     n->pd_done = true;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::Stop_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_state = 0;
                     n->pd_done = true;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::Evaluate",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     if (argc >= 2 && (argv[1].kind == PROSCENIA_VAL_F32 || argv[1].kind == PROSCENIA_VAL_F64)) {
                         const double dt = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
                         if (std::isfinite(dt) && dt > 0.0) {
                             n->pd_prev_time = n->pd_time;
                             n->pd_time += dt * n->pd_speed;
                         }
                     }
                     self->evaluate_playable_director(h, n, n->pd_time);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::Evaluate_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     if (argc >= 2 && (argv[1].kind == PROSCENIA_VAL_F32 || argv[1].kind == PROSCENIA_VAL_F64)) {
                         const double dt = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
                         if (std::isfinite(dt) && dt > 0.0) {
                             n->pd_prev_time = n->pd_time;
                             n->pd_time += dt * n->pd_speed;
                         }
                     }
                     self->evaluate_playable_director(h, n, n->pd_time);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::Destroy", tr_noop},
        {"UnityEngine.Playables.PlayableGraph::Destroy_Injected", tr_noop},
        {"UnityEngine.Playables.PlayableGraph::GetPlayableCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::GetPlayableCount_Injected",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::GetRootPlayableCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::GetRootPlayableCount_Injected",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
                 argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 std::memcpy(argv[2].as.ptr, argv[0].as.ptr, 16u);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::GetRootPlayableInternal_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
                 argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 std::memcpy(argv[2].as.ptr, argv[0].as.ptr, 16u);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::GetOutputCount", cam_zero_i32},
        {"UnityEngine.Playables.PlayableGraph::GetOutputCount_Injected", cam_zero_i32},
        {"UnityEngine.Playables.PlayableGraph::GetOutputCountByTypeInternal", cam_zero_i32},
        {"UnityEngine.Playables.PlayableGraph::GetOutputCountByTypeInternal_Injected", cam_zero_i32},
        {"UnityEngine.Playables.PlayableGraph::GetTimeUpdateMode",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             int32_t m = 1;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) m = n->pd_time_update_mode;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = m; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::GetTimeUpdateMode_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             int32_t m = 1;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) m = n->pd_time_update_mode;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = m; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::SetTimeUpdateMode",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) n->pd_time_update_mode = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::SetTimeUpdateMode_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) n->pd_time_update_mode = argv[1].as.i32;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableGraph::ConnectInternal", rt_true},
        {"UnityEngine.Playables.PlayableGraph::ConnectInternal_Injected", rt_true},
        {"UnityEngine.Playables.PlayableGraph::DisconnectInternal", tr_noop},
        {"UnityEngine.Playables.PlayableGraph::DisconnectInternal_Injected", tr_noop},
        // UnityEngine.Playables.PlayableHandle icalls (both plain and _Injected).
        {"UnityEngine.Playables.PlayableHandle::IsValid",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool ok = false;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 uint32_t ver = 0u;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 std::memcpy(&ver, static_cast<const uint8_t*>(argv[0].as.ptr) + sizeof(handle), sizeof(ver));
                 ok = (handle != nullptr && ver != 0u && self->find_native(handle) != nullptr);
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = ok ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::IsValid_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool ok = false;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 uint32_t ver = 0u;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 std::memcpy(&ver, static_cast<const uint8_t*>(argv[0].as.ptr) + sizeof(handle), sizeof(ver));
                 ok = (handle != nullptr && ver != 0u && self->find_native(handle) != nullptr);
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = ok ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetPlayState",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             int32_t st = 0;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) st = n->pd_state;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = st; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetPlayState_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             int32_t st = 0;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) st = n->pd_state;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = st; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::Play",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_state = 1;
                     n->pd_done = false;
                     if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                     self->evaluate_playable_director(h, n, n->pd_time);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::Play_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_state = 1;
                     n->pd_done = false;
                     if (n->pd_duration <= 0.0) n->pd_duration = self->resolve_playable_director_duration(h, n);
                     self->evaluate_playable_director(h, n, n->pd_time);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::Pause",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) n->pd_state = 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::Pause_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) n->pd_state = 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetSpeed",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             double sp = 1.0;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) sp = n->pd_speed;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = sp; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetSpeed_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             double sp = 1.0;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) sp = n->pd_speed;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = sp; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::SetSpeed",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_speed = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::SetSpeed_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_speed = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetTime",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             double t = 0.0;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) t = n->pd_time;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = t; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetTime_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             double t = 0.0;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) t = n->pd_time;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = t; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::SetTime",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_prev_time = n->pd_time;
                     n->pd_time = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::SetTime_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_prev_time = n->pd_time;
                     n->pd_time = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetPreviousTime",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             double t = 0.0;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) t = n->pd_prev_time;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = t; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetPreviousTime_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             double t = 0.0;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) t = n->pd_prev_time;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = t; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::IsDone",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool d = true;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) d = n->pd_done;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = d ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::IsDone_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             bool d = true;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle)) d = n->pd_done;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = d ? 1 : 0; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::SetDone",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) n->pd_done = (argv[1].as.b != 0);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::SetDone_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) n->pd_done = (argv[1].as.b != 0);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetDuration",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             double d = 0.25;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle); n && n->pd_duration > 0.0) d = n->pd_duration;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = d; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetDuration_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             double d = 0.25;
             if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (const auto* n = self->find_native(handle); n && n->pd_duration > 0.0) d = n->pd_duration;
             }
             if (out_res) { out_res->kind = PROSCENIA_VAL_F64; out_res->as.f64 = d; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::SetDuration",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_duration = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::SetDuration_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 void* handle = nullptr;
                 std::memcpy(&handle, argv[0].as.ptr, sizeof(handle));
                 if (auto* n = self->find_native_mut(handle)) {
                     n->pd_duration = (argv[1].kind == PROSCENIA_VAL_F64) ? argv[1].as.f64 : static_cast<double>(argv[1].as.f32);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetInputCount", cam_zero_i32},
        {"UnityEngine.Playables.PlayableHandle::GetInputCount_Injected", cam_zero_i32},
        {"UnityEngine.Playables.PlayableHandle::SetInputCount", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::SetInputCount_Injected", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::GetOutputCount", cam_zero_i32},
        {"UnityEngine.Playables.PlayableHandle::GetOutputCount_Injected", cam_zero_i32},
        {"UnityEngine.Playables.PlayableHandle::SetOutputCount", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::SetOutputCount_Injected", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::GetGraph",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
                 argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, argv[0].as.ptr, 16u);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetGraph_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
                 argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, argv[0].as.ptr, 16u);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Playables.PlayableHandle::GetPropagateSetTime", rt_false},
        {"UnityEngine.Playables.PlayableHandle::GetPropagateSetTime_Injected", rt_false},
        {"UnityEngine.Playables.PlayableHandle::SetPropagateSetTime", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::SetPropagateSetTime_Injected", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::GetLeadTime", shader_zero_f32},
        {"UnityEngine.Playables.PlayableHandle::GetLeadTime_Injected", shader_zero_f32},
        {"UnityEngine.Playables.PlayableHandle::SetLeadTime", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::SetLeadTime_Injected", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::Destroy", tr_noop},
        {"UnityEngine.Playables.PlayableHandle::Destroy_Injected", tr_noop},
    };
    for (const auto& b : bindings) {
        out.add(b.sig, b.fn);
    }
}

} // namespace proscenia
