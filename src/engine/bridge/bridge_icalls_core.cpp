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
#include "proscenia/core/memory.hpp"

namespace proscenia {

namespace bridge_detail {
void mark_runtime_texture_non_readable(const UnityObjectBridge* bridge, int32_t instance_id,
                                       uint32_t tex_gen);
void clear_runtime_texture_non_readable(const UnityObjectBridge* bridge, int32_t instance_id);
} // namespace bridge_detail

using namespace bridge_detail;

void UnityObjectBridge::append_icalls_core(IcallBindingList& out) {
    auto obj_offset = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                         proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = static_cast<int32_t>(offsetof(NativeAssetObject, instance_id));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_main_thread = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_set_name = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!nat) return PROSCENIA_SCRIPT_OK;
        // Per Unity Object.name docs, setting/getting name on a Component operates on its GameObject.
        if (nat->class_id != 1 && nat->owner_go) {
            nat = nat->owner_go;
        }
        if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
            nat->name_utf8.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
            nat->name_utf16 = utf8_to_utf16_basic(nat->name_utf8);
            return PROSCENIA_SCRIPT_OK;
        }
        if (argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) return PROSCENIA_SCRIPT_OK;
        const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
        nat->name_utf16.clear();
        nat->name_utf8.clear();
        if (span->begin && span->length > 0) {
            const auto* u16 = static_cast<const char16_t*>(span->begin);
            nat->name_utf16.assign(u16, u16 + static_cast<size_t>(span->length));
            for (char16_t ch : nat->name_utf16) {
                nat->name_utf8.push_back(ch < 0x80u ? static_cast<char>(ch) : '?');
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto text_get_bytes = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* nat =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* wrap = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
            if (nat) {
                wrap->data = nat->text_bytes.empty() ? nullptr
                                                     : const_cast<uint8_t*>(nat->text_bytes.data());
                wrap->size = static_cast<int32_t>(nat->text_bytes.size());
                wrap->update_flags = nat->text_bytes.empty() ? 0 : 1;
            } else {
                wrap->data = nullptr;
                wrap->size = 0;
                wrap->update_flags = 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            if (nat && h && h->vtable && h->vtable->create_byte_array) {
                proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_byte_array(h, nat->text_bytes.data(),
                                                 nat->text_bytes.size(), &arr,
                                                 out_err) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = arr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto text_get_text = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (!out_res) return PROSCENIA_SCRIPT_OK;
        out_res->kind = PROSCENIA_VAL_OBJECT;
        out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const auto* nat =
            (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
        if (!h || !h->vtable || !h->vtable->create_string) return PROSCENIA_SCRIPT_OK;
        const uint8_t* ptr = (nat && !nat->text_bytes.empty()) ? nat->text_bytes.data() : nullptr;
        size_t len = nat ? nat->text_bytes.size() : 0u;
        // Per Unity TextAsset.text docs: strip leading UTF-8 BOM if present.
        if (ptr && len >= 3u && ptr[0] == 0xEFu && ptr[1] == 0xBBu && ptr[2] == 0xBFu) {
            ptr += 3u;
            len -= 3u;
        }
        proscenia_vm_object_t s = PROSCENIA_VM_HANDLE_NULL;
        proscenia_utf8_view_t view{ptr ? reinterpret_cast<const char*>(ptr) : "", len};
        if (h->vtable->create_string(h, view, &s, out_err) == PROSCENIA_SCRIPT_OK) {
            out_res->as.obj = s;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto text_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* nat = self->attach_native(h, argv[0].as.obj, 49, "");
        if (nat && argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT &&
            argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            const std::string s = read_managed_string_utf8(h, argv[1].as.obj, 1u << 20);
            nat->text_bytes.assign(s.begin(), s.end());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto text_data_ptr = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!out_res) return PROSCENIA_SCRIPT_OK;
        out_res->kind = PROSCENIA_VAL_PTR;
        out_res->as.ptr = nullptr;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                out_res->as.ptr = const_cast<uint8_t*>(nat->text_bytes.data());
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto text_data_size = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!out_res) return PROSCENIA_SCRIPT_OK;
        out_res->kind = PROSCENIA_VAL_U64;
        out_res->as.u64 = 0u;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                out_res->as.u64 = nat->text_bytes.size();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    static const proscenia_icall_fn resources_load = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !self->assets_ || argc < 1) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string raw_path;
        if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
            raw_path.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
        } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                for (int32_t i = 0; i < span->length; ++i) {
                    const uint32_t ch = u16[i];
                    if (ch < 0x80u) raw_path.push_back(static_cast<char>(ch));
                    else if (ch < 0x800u) {
                        raw_path.push_back(static_cast<char>(0xC0u | (ch >> 6u)));
                        raw_path.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
                    } else {
                        raw_path.push_back(static_cast<char>(0xE0u | (ch >> 12u)));
                        raw_path.push_back(static_cast<char>(0x80u | ((ch >> 6u) & 0x3Fu)));
                        raw_path.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
                    }
                }
            }
        }
        if (raw_path.empty()) {
            return PROSCENIA_SCRIPT_OK;
        }
        const std::string key = to_lower_ascii(raw_path);
        const proscenia_vm_object_t req_type =
            (argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj
                                                             : PROSCENIA_VM_HANDLE_NULL;

        auto match_object = [&](const NativeAssetObject* root) -> proscenia_vm_object_t {
            if (!root || !h->vtable->resolve_handle) return PROSCENIA_VM_HANDLE_NULL;
            auto matches = [&](const NativeAssetObject* cand) -> proscenia_vm_object_t {
                if (!cand || cand->gc_handle == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, cand->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                    obj == PROSCENIA_VM_HANDLE_NULL) {
                    return PROSCENIA_VM_HANDLE_NULL;
                }
                if (req_type == PROSCENIA_VM_HANDLE_NULL || !h->vtable->is_instance_of_type) {
                    return obj;
                }
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, obj, req_type, &ok) == PROSCENIA_SCRIPT_OK &&
                    ok) {
                    return obj;
                }
                return PROSCENIA_VM_HANDLE_NULL;
            };

            if (const auto direct = matches(root); direct != PROSCENIA_VM_HANDLE_NULL) {
                return direct;
            }
            // Match Unity Resources.Load(path, typeof(T)) semantics: when the asset is a GameObject
            // prefab and T is a Component type, return the first assignable component.
            if (root->class_id == 1) {
                for (const auto* comp : root->components) {
                    if (const auto hit = matches(comp); hit != PROSCENIA_VM_HANDLE_NULL) {
                        return hit;
                    }
                }
            }
            return PROSCENIA_VM_HANDLE_NULL;
        };

        if (auto it = self->by_resource_key_.find(key); it != self->by_resource_key_.end()) {
            const proscenia_vm_object_t hit = match_object(it->second);
            if (hit != PROSCENIA_VM_HANDLE_NULL) {
                if (out_res) out_res->as.obj = hit;
                return PROSCENIA_SCRIPT_OK;
            }
        }

        auto refs = self->assets_->load_resources(key);
        if (refs.empty()) {
            log_message(LogLevel::Warning, "Resources.Load miss: " + key);
            return PROSCENIA_SCRIPT_OK;
        }
        for (const auto& ref : refs) {
            auto mat_r = self->materialize_object(h, ref, out_err, 0);
            if (!mat_r || !mat_r.value()) {
                log_message(LogLevel::Warning,
                            "Resources.Load unmaterialized class_id=" +
                                std::to_string(ref.object->class_id) + " key=" + key +
                                (mat_r ? "" : (" (" + mat_r.error().message + ")")));
                continue;
            }
            NativeAssetObject* nat = mat_r.value();
            if (refs.size() == 1u) {
                self->by_resource_key_.emplace(key, nat);
            }
            const proscenia_vm_object_t matched = match_object(nat);
            if (matched != PROSCENIA_VM_HANDLE_NULL) {
                log_message(LogLevel::Info,
                            "Resources.Load ok: " + key +
                                " class_id=" + std::to_string(nat->class_id) +
                                " name=" + nat->name_utf8 +
                                (nat->class_id == 49
                                     ? (" (" + std::to_string(nat->text_bytes.size()) + " bytes)")
                                     : nat->class_id == 1
                                           ? (" (comps=" + std::to_string(nat->components.size()) +
                                              ", matched=1)")
                                           : ""));
                if (out_res) {
                    out_res->as.obj = matched;
                }
                return PROSCENIA_SCRIPT_OK;
            }
        }
        if (out_res) {
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto resources_load_all = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !self->assets_ || !h || !h->vtable->create_object_array) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string raw_path;
        if (argc >= 1) {
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                raw_path.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                raw_path = uwr_read_span_or_str(argv[0]);
            } else if (argv[0].kind == PROSCENIA_VAL_OBJECT &&
                       argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                raw_path = read_managed_string_utf8(h, argv[0].as.obj, 1024u);
            }
        }
        const proscenia_vm_object_t req_type =
            (argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        auto refs = self->assets_->load_resources_prefix(raw_path);
        std::vector<proscenia_vm_object_t> matched;
        std::unordered_set<NativeAssetObject*> seen;
        matched.reserve(refs.size());
        auto try_add = [&](NativeAssetObject* cand) {
            if (!cand || !seen.insert(cand).second || cand->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
                !h->vtable->resolve_handle) {
                return;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, cand->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                return;
            }
            if (req_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, obj, req_type, &ok) != PROSCENIA_SCRIPT_OK ||
                    !ok) {
                    return;
                }
            }
            matched.push_back(obj);
        };
        for (const auto& ref : refs) {
            auto mat_r = self->materialize_object(h, ref, out_err, 0);
            if (!mat_r || !mat_r.value()) continue;
            NativeAssetObject* nat = mat_r.value();
            try_add(nat);
            if (nat->class_id == 1) {
                for (auto* comp : nat->components) {
                    try_add(comp);
                }
            }
        }
        const proscenia_vm_class_t elem_cls =
            self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Object");
        if (elem_cls != PROSCENIA_VM_HANDLE_NULL && out_res) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, elem_cls,
                                               matched.empty() ? nullptr : matched.data(),
                                               matched.size(), &arr, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto json_from_internal = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!h || argc < 3) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string json_storage;
        std::string_view json;
        if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
            json = std::string_view(argv[0].as.utf8.data, argv[0].as.utf8.length);
        } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            json_storage = uwr_read_span_or_str(argv[0]);
            json = json_storage;
        }
        if (json.empty()) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t target =
            (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
        if (target == PROSCENIA_VM_HANDLE_NULL && argv[2].kind == PROSCENIA_VAL_OBJECT &&
            argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object_from_type) {
            const auto st =
                h->vtable->create_object_from_type(h, argv[2].as.obj, &target, out_err);
            if (st != PROSCENIA_SCRIPT_OK) {
                return st;
            }
            if (target != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_object_class &&
                h->vtable->find_method && h->vtable->invoke_method) {
                proscenia_vm_class_t tcls = PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_method_t m_ctor = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->get_object_class(h, target, &tcls) == PROSCENIA_SCRIPT_OK &&
                    tcls != PROSCENIA_VM_HANDLE_NULL &&
                    h->vtable->find_method(h, tcls, ".ctor", 0u, &m_ctor) == PROSCENIA_SCRIPT_OK &&
                    m_ctor != PROSCENIA_VM_HANDLE_NULL) {
                    char cbuf[128] = {};
                    proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                    (void)h->vtable->invoke_method(h, m_ctor, target, 0u, nullptr, nullptr, &cerr);
                }
            }
        }
        if (target != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_gc_handle_t target_pin = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->retain_handle) {
                (void)h->vtable->retain_handle(h, target, 0, &target_pin);
            }
            (void)populate_json_object(json, h, target, out_err);
            if (target_pin != PROSCENIA_VM_HANDLE_NULL && h->vtable->release_handle) {
                (void)h->vtable->release_handle(h, target_pin);
            }
            log_message(LogLevel::Info, "JsonUtility.FromJsonInternal ok (" +
                                            std::to_string(json.size()) + " bytes)");
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = target;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto json_to_internal = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const proscenia_vm_object_t obj =
            (argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT) ? argv[0].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        const bool pretty =
            (argc >= 2 && (argv[1].kind == PROSCENIA_VAL_BOOL || argv[1].kind == PROSCENIA_VAL_I32))
                ? (argv[1].as.b != 0)
                : false;
        proscenia_vm_gc_handle_t obj_pin = PROSCENIA_VM_HANDLE_NULL;
        if (h && obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->retain_handle) {
            (void)h->vtable->retain_handle(h, obj, 0, &obj_pin);
        }
        const std::string utf8 = (h && obj != PROSCENIA_VM_HANDLE_NULL)
                                     ? serialize_json_object(self, h, obj, pretty)
                                     : std::string("{}");
        if (obj_pin != PROSCENIA_VM_HANDLE_NULL && h && h->vtable->release_handle) {
            (void)h->vtable->release_handle(h, obj_pin);
        }
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[2].as.ptr);
            if (self) {
                self->last_json_utf16_ = utf8_to_utf16_basic(utf8);
                span->begin = self->last_json_utf16_.data();
                span->length = static_cast<int32_t>(self->last_json_utf16_.size());
            } else {
                static const char16_t kEmptyObj[] = u"{}";
                span->begin = kEmptyObj;
                span->length = 2;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res) {
            return return_managed_u16_str(h, utf8_to_utf16_basic(utf8), out_res, out_err);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto resources_load_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        proscenia_value_t obj_res{};
        const auto st = resources_load(ud, h, argc, argv, &obj_res, out_err);
        if (st != PROSCENIA_SCRIPT_OK) return st;
        if (out_res && obj_res.kind == PROSCENIA_VAL_OBJECT &&
            obj_res.as.obj != PROSCENIA_VM_HANDLE_NULL && h && h->vtable->get_gc_handle_intptr) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            const auto* nat = self ? self->find_native(extract_native_ptr(h, obj_res)) : nullptr;
            if (nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto so_create_from_type = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object_from_type) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        const auto st = h->vtable->create_object_from_type(h, argv[0].as.obj, &vm_obj, out_err);
        if (st != PROSCENIA_SCRIPT_OK) {
            return st;
        }
        NativeAssetObject* nat = self->attach_native(h, vm_obj, 114, {});
        (void)nat;
        if (out_res) {
            out_res->as.obj = vm_obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto so_create_from_type_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object_from_type) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t vm_obj = PROSCENIA_VM_HANDLE_NULL;
        const auto st = h->vtable->create_object_from_type(h, argv[0].as.obj, &vm_obj, out_err);
        if (st != PROSCENIA_SCRIPT_OK) {
            return st;
        }
        NativeAssetObject* nat = self->attach_native(h, vm_obj, 114, {});
        if (out_res && nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->get_gc_handle_intptr) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto so_attach_native = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        (void)self->attach_native(h, argv[0].as.obj, 114, {});
        return PROSCENIA_SCRIPT_OK;
    };
    auto debug_internal_log = [](void*, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Unity 6000.x: Internal_Log_Injected(LogType level, LogOption logOptions,
        //   ref ManagedSpanWrapper msg, IntPtr obj)
        const int32_t log_type =
            (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_OBJECT))
                ? static_cast<int32_t>(argv[0].as.u64 & 0xFFFFFFFFu)
                : 3;
        std::string text;
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_UTF8_VIEW && argv[2].as.utf8.data) {
            text.assign(argv[2].as.utf8.data, argv[2].as.utf8.length);
        } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[2].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                text.reserve(static_cast<size_t>(span->length));
                for (int32_t i = 0; i < span->length; ++i) {
                    const uint16_t c = static_cast<uint16_t>(u16[i]);
                    if (c < 0x80u) text.push_back(static_cast<char>(c));
                    else if (c < 0x800u) {
                        text.push_back(static_cast<char>(0xC0u | (c >> 6u)));
                        text.push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
                    } else {
                        text.push_back(static_cast<char>(0xE0u | (c >> 12u)));
                        text.push_back(static_cast<char>(0x80u | ((c >> 6u) & 0x3Fu)));
                        text.push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
                    }
                }
            }
        }
        // Fallback: if Unity passes (LogType, LogOption, msg, obj), note empty string cleanly.
        const LogLevel lvl = (log_type == 0 || log_type == 1 || log_type == 4) ? LogLevel::Error
                             : (log_type == 2)                                 ? LogLevel::Warning
                                                                               : LogLevel::Info;
        log_message(lvl, "[Unity] " + text);
        return PROSCENIA_SCRIPT_OK;
    };
    auto debug_internal_log_exception = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                           const proscenia_value_t* argv, proscenia_value_t*,
                                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        std::string msg = "<exception>";
        if (h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_object_class &&
            h->vtable->find_method && h->vtable->invoke_method) {
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_ts = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, argv[0].as.obj, &cls) == PROSCENIA_SCRIPT_OK && cls &&
                h->vtable->find_method(h, cls, "ToString", 0u, &m_ts) == PROSCENIA_SCRIPT_OK && m_ts) {
                proscenia_value_t sv{};
                if (h->vtable->invoke_method(h, m_ts, argv[0].as.obj, 0u, nullptr, &sv, nullptr) ==
                    PROSCENIA_SCRIPT_OK) {
                    if (sv.kind == PROSCENIA_VAL_UTF8_VIEW && sv.as.utf8.data) {
                        msg.assign(sv.as.utf8.data, sv.as.utf8.length);
                    } else if (sv.kind == PROSCENIA_VAL_OBJECT &&
                               sv.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                        msg = read_managed_string_utf8(h, sv.as.obj, 2048u);
                    }
                }
            }
        }
        log_message(LogLevel::Error, "[UnityException] " + msg);
        return PROSCENIA_SCRIPT_OK;
    };
    auto awaitable_wireup = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Proscenia drives Awaitable.OnUpdate() / OnEndOfFrame() explicitly from the frame loop.
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_clone_single_parent = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        if (auto* nat = self->find_native_mut(cached)) {
            if (nat->class_id == 1 || nat->owner_go) {
                NativeAssetObject* p_tr = nullptr;
                if (argc >= 2) {
                    void* pc = (argv[1].kind == PROSCENIA_VAL_PTR) ? argv[1].as.ptr : nullptr;
                    if (!pc && argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj &&
                        h->vtable->get_field_ptr) {
                        (void)h->vtable->get_field_ptr(h, argv[1].as.obj, "m_CachedPtr", &pc);
                    }
                    if (auto* pn = self->find_native_mut(pc)) {
                        p_tr = (pn->class_id == 4 || pn->class_id == 224) ? pn : pn->transform;
                    }
                }
                char cbuf[256] = {};
                proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                nat = self->clone_hierarchy(h, nat, p_tr, &cerr);
            } else {
                mark_hierarchy_prefab(nat, false);
                self->awaken_hierarchy_immediate(h, nat);
            }
            if (nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle &&
                out_res) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_clone_single_parent_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
            NativeAssetObject* p_tr = nullptr;
            if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                if (auto* parent_nat = self->find_native_mut(argv[1].as.ptr)) {
                    p_tr = (parent_nat->class_id == 4 || parent_nat->class_id == 224)
                               ? parent_nat
                               : parent_nat->transform;
                }
            }
            if (nat->class_id == 1 || nat->owner_go) {
                char cbuf[256] = {};
                proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                nat = self->clone_hierarchy(h, nat, p_tr, &cerr);
            } else {
                mark_hierarchy_prefab(nat, false);
                auto* tr = (nat->class_id == 4 || nat->class_id == 224) ? nat : nat->transform;
                if (!tr && nat->owner_go) tr = nat->owner_go->transform;
                if (tr && p_tr && tr != p_tr && !tr->parent) {
                    tr->parent = p_tr;
                    p_tr->children.push_back(tr);
                }
                self->awaken_hierarchy_immediate(h, nat);
            }
            if (nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                h->vtable->get_gc_handle_intptr && out_res) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = gc_ptr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mb_start_coroutine = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* owner_ptr = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!owner_ptr && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &owner_ptr);
        }
        NativeAssetObject* owner = owner_ptr ? self->find_native_mut(owner_ptr) : nullptr;
        const proscenia_vm_object_t co_obj =
            self->start_coroutine_enumerator(h, owner, argv[1].as.obj, "", out_err);
        if (out_res) {
            out_res->as.obj = co_obj;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mb_start_coroutine_by_name =
        [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t* out_res,
           proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 2 || !h->vtable->get_object_class || !h->vtable->find_method ||
            !h->vtable->invoke_method) {
            return PROSCENIA_SCRIPT_OK;
        }
        const std::string method_name = uwr_read_span_or_str(argv[1]);
        if (method_name.empty()) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* owner_ptr = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        proscenia_vm_object_t owner_obj =
            (argv[0].kind == PROSCENIA_VAL_OBJECT) ? argv[0].as.obj : PROSCENIA_VM_HANDLE_NULL;
        if (!owner_ptr && owner_obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, owner_obj, "m_CachedPtr", &owner_ptr);
        }
        NativeAssetObject* owner = owner_ptr ? self->find_native_mut(owner_ptr) : nullptr;
        if (owner_obj == PROSCENIA_VM_HANDLE_NULL && owner &&
            owner->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle) {
            (void)h->vtable->resolve_handle(h, owner->gc_handle, &owner_obj);
        }
        if (owner_obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->get_object_class(h, owner_obj, &cls) != PROSCENIA_SCRIPT_OK ||
            cls == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const bool has_arg = (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT &&
                              argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL);
        proscenia_vm_method_t m_target = PROSCENIA_VM_HANDLE_NULL;
        uint32_t invoke_argc = 0u;
        if (has_arg && h->vtable->find_method(h, cls, method_name.c_str(), 1u, &m_target) ==
                           PROSCENIA_SCRIPT_OK &&
            m_target != PROSCENIA_VM_HANDLE_NULL) {
            invoke_argc = 1u;
        } else if (h->vtable->find_method(h, cls, method_name.c_str(), 0u, &m_target) ==
                       PROSCENIA_SCRIPT_OK &&
                   m_target != PROSCENIA_VM_HANDLE_NULL) {
            invoke_argc = 0u;
        } else if (h->vtable->find_method(h, cls, method_name.c_str(), 1u, &m_target) ==
                       PROSCENIA_SCRIPT_OK &&
                   m_target != PROSCENIA_VM_HANDLE_NULL) {
            invoke_argc = 1u;
        }
        if (m_target == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_value_t call_arg{};
        call_arg.kind = PROSCENIA_VAL_OBJECT;
        call_arg.as.obj = (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT)
                              ? argv[2].as.obj
                              : PROSCENIA_VM_HANDLE_NULL;
        proscenia_value_t rv{};
        char ebuf[256] = {};
        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
        const auto st = h->vtable->invoke_method(h, m_target, owner_obj, invoke_argc,
                                                 invoke_argc ? &call_arg : nullptr, &rv, &eb);
        if (st != PROSCENIA_SCRIPT_OK) {
            log_message(LogLevel::Warning,
                        "StartCoroutine('" + method_name + "') warning: " + ebuf);
            return PROSCENIA_SCRIPT_OK;
        }
        if (rv.kind == PROSCENIA_VAL_OBJECT && rv.as.obj != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_class_t rcls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, rv.as.obj, &rcls) == PROSCENIA_SCRIPT_OK &&
                find_ienumerator_move_next(h, rcls) != PROSCENIA_VM_HANDLE_NULL) {
                const proscenia_vm_object_t co_obj =
                    self->start_coroutine_enumerator(h, owner, rv.as.obj, method_name, out_err);
                if (out_res) {
                    out_res->as.obj = co_obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mb_stop_coroutine_by_name = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t*,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* owner_ptr = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!owner_ptr && argv[0].kind == PROSCENIA_VAL_OBJECT &&
            argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &owner_ptr);
        }
        const NativeAssetObject* owner = owner_ptr ? self->find_native_mut(owner_ptr) : nullptr;
        const std::string method_name = uwr_read_span_or_str(argv[1]);
        if (method_name.empty()) {
            return PROSCENIA_SCRIPT_OK;
        }
        for (auto& co : self->coroutines_) {
            if (!co.cancelled && (!owner || co.owner == owner) && co.method_name == method_name) {
                co.cancelled = true;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mb_stop_coroutine_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        for (auto& co : self->coroutines_) {
            if (co.cancelled) continue;
            proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
            if (co.coroutine_gc != PROSCENIA_VM_HANDLE_NULL &&
                h->vtable->resolve_handle(h, co.coroutine_gc, &resolved) == PROSCENIA_SCRIPT_OK &&
                resolved == argv[1].as.obj) {
                co.cancelled = true;
            } else if (!co.stack.empty() && co.stack.front() != PROSCENIA_VM_HANDLE_NULL &&
                       h->vtable->resolve_handle(h, co.stack.front(), &resolved) ==
                           PROSCENIA_SCRIPT_OK &&
                       resolved == argv[1].as.obj) {
                co.cancelled = true;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto mb_stop_all_coroutines = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* owner_ptr = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!owner_ptr && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj && h &&
            h->vtable && h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &owner_ptr);
        }
        if (!owner_ptr) return PROSCENIA_SCRIPT_OK;
        const auto* owner = self->find_native(owner_ptr);
        for (auto& co : self->coroutines_) {
            if (co.owner == owner) co.cancelled = true;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_get_fs = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->fullscreen_mode_ != 3) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_set_fs = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            const bool fs = (argv[0].kind == PROSCENIA_VAL_BOOL) ? (argv[0].as.b != 0)
                                                              : (argv[0].as.i32 != 0);
            self->fullscreen_mode_ = fs ? 1 : 3;
            if (self->screen_mode_cb_) {
                self->screen_mode_cb_(self->screen_width_, self->screen_height_,
                                      self->fullscreen_mode_);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_fs_mode = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->fullscreen_mode_ : 3; // FullScreenMode.Windowed
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_set_fs_mode = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            int32_t mode = 3;
            if (argv[0].kind == PROSCENIA_VAL_I32) {
                mode = argv[0].as.i32;
            } else if (argv[0].kind == PROSCENIA_VAL_U32) {
                mode = static_cast<int32_t>(argv[0].as.u32);
            }
            self->fullscreen_mode_ = std::clamp(mode, 0, 3);
            if (self->screen_mode_cb_) {
                self->screen_mode_cb_(self->screen_width_, self->screen_height_,
                                      self->fullscreen_mode_);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_set_res = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        const int32_t w = (argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32 : self->screen_width_;
        const int32_t h = (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : self->screen_height_;
        int32_t mode = self->fullscreen_mode_;
        if (argc >= 3) {
            if (argv[2].kind == PROSCENIA_VAL_BOOL) {
                mode = (argv[2].as.b != 0) ? 1 : 3;
            } else if (argv[2].kind == PROSCENIA_VAL_I32) {
                mode = std::clamp(argv[2].as.i32, 0, 3);
            } else if (argv[2].kind == PROSCENIA_VAL_U32) {
                mode = std::clamp(static_cast<int32_t>(argv[2].as.u32), 0, 3);
            }
        }
        if (w > 0 && h > 0) {
            self->screen_width_ = w;
            self->screen_height_ = h;
        }
        self->fullscreen_mode_ = mode;
        if (self->screen_mode_cb_) {
            self->screen_mode_cb_(self->screen_width_, self->screen_height_,
                                  self->fullscreen_mode_);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_cur_res = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            struct UnityRes {
                int32_t w;
                int32_t h;
                uint32_t num;
                uint32_t den;
            };
            const UnityRes res{self ? self->screen_width_ : 1280,
                               self ? self->screen_height_ : 720, 60u, 1u};
            std::memcpy(argv[0].as.ptr, &res, sizeof(res));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_resolutions_inj = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            struct UnityRes {
                int32_t w;
                int32_t h;
                uint32_t num;
                uint32_t den;
            };
            static UnityRes kRes[4] = {};
            kRes[0] = {1280, 720, 60u, 1u};
            kRes[1] = {1920, 1080, 60u, 1u};
            kRes[2] = {2560, 1440, 60u, 1u};
            int32_t count = 3;
            if (self && self->screen_width_ > 0 && self->screen_height_ > 0) {
                bool exists = false;
                for (int32_t i = 0; i < count; ++i) {
                    if (kRes[i].w == self->screen_width_ && kRes[i].h == self->screen_height_) {
                        exists = true;
                        break;
                    }
                }
                if (!exists) {
                    kRes[count++] = {self->screen_width_, self->screen_height_, 60u, 1u};
                    std::sort(kRes, kRes + count, [](const UnityRes& a, const UnityRes& b) {
                        return (a.w != b.w) ? (a.w < b.w) : (a.h < b.h);
                    });
                }
            }
            auto* wrap = static_cast<BlittableArrayWrapper*>(argv[0].as.ptr);
            wrap->data = kRes;
            wrap->size = count;
            wrap->update_flags = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_safe_area_inj = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const float rect[4] = {0.0f, 0.0f,
                                   static_cast<float>(self ? self->screen_width_ : 1280),
                                   static_cast<float>(self ? self->screen_height_ : 720)};
            std::memcpy(argv[0].as.ptr, rect, sizeof(rect));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_orientation = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 3; // ScreenOrientation.LandscapeLeft
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_os_family = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const int32_t bt = (self && self->assets_) ? self->assets_->target_platform() : 0;
            if (bt == 5 || bt == 19) {
                out_res->as.i32 = 2; // OperatingSystemFamily.Windows
            } else if (bt == 2 || bt == 3 || bt == 4 || bt == 27) {
                out_res->as.i32 = 1; // OperatingSystemFamily.MacOSX
            } else if (bt == 24) {
                out_res->as.i32 = 3; // OperatingSystemFamily.Linux
            } else if (bt == 13 || bt == 9) {
                out_res->as.i32 = 0; // OperatingSystemFamily.Other
            } else {
#if defined(__APPLE__)
                out_res->as.i32 = 1; // OperatingSystemFamily.MacOSX
#elif defined(_WIN32)
                out_res->as.i32 = 2; // OperatingSystemFamily.Windows
#elif defined(__ANDROID__)
                out_res->as.i32 = 0; // OperatingSystemFamily.Other (Android)
#elif defined(__linux__)
                out_res->as.i32 = 3; // OperatingSystemFamily.Linux
#else
                out_res->as.i32 = 0; // OperatingSystemFamily.Other
#endif
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_clone_single = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (auto* nat = self->find_native_mut(argv[0].as.ptr)) {
            if (nat->class_id == 1 || nat->owner_go) {
                char cbuf[256] = {};
                proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                nat = self->clone_hierarchy(h, nat, nullptr, &cerr);
            } else {
                mark_hierarchy_prefab(nat, false);
                self->awaken_hierarchy_immediate(h, nat);
            }
            // Unity 6's Internal_CloneSingle_Injected returns IntPtr decoded by
            // UnmarshalUnityObject via GCHandle.FromIntPtr -> Target.
            if (nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
                h->vtable->get_gc_handle_intptr) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) ==
                        PROSCENIA_SCRIPT_OK &&
                    out_res) {
                    out_res->as.ptr = gc_ptr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_platform = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const int32_t bt = (self && self->assets_) ? self->assets_->target_platform() : 0;
            if (bt == 5 || bt == 19) {
                out_res->as.i32 = 2; // RuntimePlatform.WindowsPlayer
            } else if (bt == 2 || bt == 3 || bt == 4 || bt == 27) {
                out_res->as.i32 = 1; // RuntimePlatform.OSXPlayer
            } else if (bt == 9) {
                out_res->as.i32 = 8; // RuntimePlatform.IPhonePlayer
            } else if (bt == 13) {
                out_res->as.i32 = 11; // RuntimePlatform.Android
            } else if (bt == 24) {
                out_res->as.i32 = 13; // RuntimePlatform.LinuxPlayer
            } else {
#if defined(__APPLE__)
#if TARGET_OS_IPHONE
                out_res->as.i32 = 8; // RuntimePlatform.IPhonePlayer
#else
                out_res->as.i32 = 1; // RuntimePlatform.OSXPlayer
#endif
#elif defined(_WIN32)
                out_res->as.i32 = 2; // RuntimePlatform.WindowsPlayer
#elif defined(__ANDROID__)
                out_res->as.i32 = 11; // RuntimePlatform.Android
#else
                out_res->as.i32 = 13; // RuntimePlatform.LinuxPlayer
#endif
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_is_playing = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_is_focused = [](void* ud, proscenia_script_host_t*, uint32_t,
                                 const proscenia_value_t*, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (!self || self->app_focused_) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_data_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                    const proscenia_value_t*, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(h, self ? self->data_path_utf16_ : std::u16string{}, out_res,
                                      out_err);
    };
    auto app_get_streaming_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                         const proscenia_value_t*, proscenia_value_t* out_res,
                                         proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(
            h, self ? self->streaming_assets_path_utf16_ : std::u16string{}, out_res, out_err);
    };
    auto app_get_persistent_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                          const proscenia_value_t*, proscenia_value_t* out_res,
                                          proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(
            h, self ? self->persistent_data_path_utf16_ : std::u16string{}, out_res, out_err);
    };
    auto app_get_temp_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                    const proscenia_value_t*, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(h, self ? self->temp_cache_path_utf16_ : std::u16string{},
                                      out_res, out_err);
    };
    auto app_get_data_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->data_path_utf16_.data();
            span->length = static_cast<int32_t>(self->data_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_streaming_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->streaming_assets_path_utf16_.data();
            span->length = static_cast<int32_t>(self->streaming_assets_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_persistent_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->persistent_data_path_utf16_.data();
            span->length = static_cast<int32_t>(self->persistent_data_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_temp_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->temp_cache_path_utf16_.data();
            span->length = static_cast<int32_t>(self->temp_cache_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_console_log_path_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                           const proscenia_value_t*, proscenia_value_t* out_res,
                                           proscenia_error_buf_t* out_err)
        -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(h, self ? self->console_log_path_utf16_ : std::u16string{},
                                      out_res, out_err);
    };
    auto app_get_console_log_path = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->console_log_path_utf16_.data();
            span->length = static_cast<int32_t>(self->console_log_path_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_company_name_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t* out_err)
        -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(h, self ? self->app_company_utf16_ : std::u16string{},
                                      out_res, out_err);
    };
    auto app_get_company_name = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->app_company_utf16_.data();
            span->length = static_cast<int32_t>(self->app_company_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_product_name_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t* out_err)
        -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(h, self ? self->app_product_utf16_ : std::u16string{},
                                      out_res, out_err);
    };
    auto app_get_product_name = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->app_product_utf16_.data();
            span->length = static_cast<int32_t>(self->app_product_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_version_str = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        return return_managed_u16_str(h, self ? self->app_version_utf16_ : std::u16string{},
                                      out_res, out_err);
    };
    auto app_get_version = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = self->app_version_utf16_.data();
            span->length = static_cast<int32_t>(self->app_version_utf16_.size());
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_system_language = [](void*, proscenia_script_host_t*, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 10; // SystemLanguage.English
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_internal_create = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string name;
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
            name.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
        } else if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                name.reserve(static_cast<size_t>(span->length));
                for (int32_t i = 0; i < span->length; ++i) {
                    const uint32_t ch = u16[i];
                    if (ch < 0x80u) name.push_back(static_cast<char>(ch));
                    else if (ch < 0x800u) {
                        name.push_back(static_cast<char>(0xC0u | (ch >> 6u)));
                        name.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
                    } else {
                        name.push_back(static_cast<char>(0xE0u | (ch >> 12u)));
                        name.push_back(static_cast<char>(0x80u | ((ch >> 6u) & 0x3Fu)));
                        name.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
                    }
                }
            }
        }
        NativeAssetObject* go_nat = self->attach_native(h, argv[0].as.obj, 1, name);
        go_nat->scene_handle = self->active_scene_handle_ > 0 ? self->active_scene_handle_ : 1;
        if (self->cls_transform_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
            proscenia_vm_object_t tr_obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, self->cls_transform_, &tr_obj, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                tr_obj != PROSCENIA_VM_HANDLE_NULL) {
                NativeAssetObject* tr_nat = self->attach_native(h, tr_obj, 4, name);
                tr_nat->owner_go = go_nat;
                tr_nat->scene_handle = go_nat->scene_handle;
                go_nat->transform = tr_nat;
                go_nat->components.push_back(tr_nat);
            }
        }
        log_message(LogLevel::Info, "GameObject.Internal_CreateGameObject ok: " + name);
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_add_component = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const bool return_object = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT);
        if (out_res) {
            out_res->kind = return_object ? PROSCENIA_VAL_OBJECT : PROSCENIA_VAL_PTR;
            if (return_object) {
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            } else {
                out_res->as.ptr = nullptr;
            }
        }
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object_from_type) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* go_nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!go_nat) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t comp_obj = PROSCENIA_VM_HANDLE_NULL;
        const auto st = h->vtable->create_object_from_type(h, argv[1].as.obj, &comp_obj, out_err);
        if (st != PROSCENIA_SCRIPT_OK || comp_obj == PROSCENIA_VM_HANDLE_NULL) {
            return st;
        }
        NativeAssetObject* comp_nat = self->attach_native(h, comp_obj, 114, go_nat->name_utf8);
        if (h->vtable->get_object_class) {
            proscenia_vm_class_t actual_cls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, comp_obj, &actual_cls) == PROSCENIA_SCRIPT_OK) {
                auto has_m = [&](const char* nm, uint32_t np) -> bool {
                    if (!h->vtable->find_method) return false;
                    proscenia_vm_method_t pm = PROSCENIA_VM_HANDLE_NULL;
                    return h->vtable->find_method(h, actual_cls, nm, np, &pm) == PROSCENIA_SCRIPT_OK &&
                           pm != PROSCENIA_VM_HANDLE_NULL;
                };
                if (actual_cls == self->cls_canvas_ ||
                    (self->cls_canvas_ == PROSCENIA_VM_HANDLE_NULL &&
                     has_m("get_overrideSorting", 0u))) {
                    comp_nat->class_id = 223;
                    self->cls_canvas_ = actual_cls;
                } else if (actual_cls == self->cls_canvas_group_ ||
                           (self->cls_canvas_group_ == PROSCENIA_VM_HANDLE_NULL &&
                            has_m("get_ignoreParentGroups", 0u))) {
                    comp_nat->class_id = 225;
                    self->cls_canvas_group_ = actual_cls;
                } else if (actual_cls == self->cls_canvas_renderer_ ||
                           (self->cls_canvas_renderer_ == PROSCENIA_VM_HANDLE_NULL &&
                            has_m("get_hasPopInstruction", 0u))) {
                    comp_nat->class_id = 222;
                    self->cls_canvas_renderer_ = actual_cls;
                } else if (actual_cls == self->cls_rect_transform_ ||
                           (has_m("get_sizeDelta", 0u) && has_m("get_anchorMin", 0u))) {
                    comp_nat->class_id = 224;
                } else if (actual_cls == self->cls_transform_) {
                    comp_nat->class_id = 4;
                } else if (actual_cls == self->cls_sprite_renderer_ ||
                           (has_m("get_flipX", 0u) && has_m("get_sprite", 0u))) {
                    comp_nat->class_id = 212;
                } else if ((self->cls_sprite_mask_ != PROSCENIA_VM_HANDLE_NULL &&
                            actual_cls == self->cls_sprite_mask_) ||
                           (has_m("get_alphaCutoff", 0u) && has_m("get_sprite", 0u))) {
                    comp_nat->class_id = 331;
                } else if (actual_cls == self->cls_mesh_filter_ ||
                           has_m("get_sharedMesh", 0u)) {
                    comp_nat->class_id = 33;
                } else if (actual_cls == self->cls_mesh_renderer_ ||
                           has_m("get_subMeshStartIndex", 0u)) {
                    comp_nat->class_id = 23;
                } else if (actual_cls == self->cls_camera_ || has_m("get_orthographicSize", 0u)) {
                    comp_nat->class_id = 20;
                } else if ((self->cls_audio_source_ != PROSCENIA_VM_HANDLE_NULL &&
                            actual_cls == self->cls_audio_source_) ||
                           has_m("get_spatialBlend", 0u)) {
                    comp_nat->class_id = 82;
                    self->cls_audio_source_ = actual_cls;
                } else if (has_m("MovePosition", 1u)) {
                    comp_nat->class_id = 50;
                } else if (has_m("get_isTrigger", 0u) && has_m("get_attachedRigidbody", 0u)) {
                    comp_nat->class_id = 61;
                }
                if (has_m("get_onClick", 0u)) {
                    comp_nat->is_button = true;
                }
                if (has_m("get_uvRect", 0u) && has_m("set_texture", 1u)) {
                    comp_nat->ui_has_graphic = true;
                    comp_nat->ui_is_raw_image = true;
                } else if (has_m("get_sprite", 0u) && has_m("get_type", 0u)) {
                    comp_nat->ui_has_graphic = true;
                    comp_nat->ui_is_raw_image = false;
                } else if (has_m("get_text", 0u) && has_m("set_text", 1u)) {
                    comp_nat->ui_has_text = true;
                    comp_nat->ui_is_tmp = has_m("get_fontSizeMax", 0u);
                } else if (has_m("get_raycastTarget", 0u) && has_m("get_canvasRenderer", 0u) &&
                           has_m("get_mainTexture", 0u) && !has_m("get_textComponent", 0u) &&
                           comp_nat->script_full_name.find("ShadowRenderer") == std::string::npos &&
                           comp_nat->script_full_name.find("TMP_SubMeshUI") == std::string::npos) {
                    comp_nat->ui_has_graphic = true;
                    comp_nat->ui_is_raw_image = false;
                }
                if (has_m("get_showMaskGraphic", 0u)) {
                    comp_nat->ui_has_mask = true;
                }
                if (has_m("get_padding", 0u) && has_m("get_softness", 0u)) {
                    comp_nat->ui_has_rect_mask_2d = true;
                }
                if (has_m("get_isOn", 0u)) {
                    comp_nat->is_toggle = true;
                }
                if (has_m("Show", 0u) && has_m("Hide", 0u) && has_m("get_options", 0u)) {
                    comp_nat->is_dropdown = true;
                }
                if (has_m("get_normalizedValue", 0u) && has_m("set_normalizedValue", 1u)) {
                    comp_nat->is_slider = true;
                }
                if (has_m("OnScroll", 1u)) {
                    comp_nat->is_scroll_rect = true;
                }
                if (!comp_nat->ui_has_graphic && !comp_nat->ui_has_text &&
                    comp_nat->layout_group.kind == LayoutGroupKind::None &&
                    !comp_nat->layout_elem.has_element &&
                    (has_m("get_preferredHeight", 0u) ||
                     has_m("UnityEngine.UI.ILayoutElement.get_preferredHeight", 0u)) &&
                    (has_m("get_preferredWidth", 0u) ||
                     has_m("UnityEngine.UI.ILayoutElement.get_preferredWidth", 0u)) &&
                    (has_m("get_layoutPriority", 0u) ||
                     has_m("UnityEngine.UI.ILayoutElement.get_layoutPriority", 0u))) {
                    comp_nat->is_custom_layout_element = true;
                }
                if (!comp_nat->is_button && !comp_nat->is_toggle && !comp_nat->is_dropdown &&
                    !comp_nat->is_slider) {
                    uint8_t pmask = 0u;
                    if (has_m("OnPointerEnter", 1u)) pmask |= 0x01u;
                    if (has_m("OnPointerDown", 1u)) pmask |= 0x02u;
                    if (has_m("OnPointerUp", 1u)) pmask |= 0x04u;
                    if (has_m("OnPointerClick", 1u)) pmask |= 0x08u;
                    if (has_m("OnPointerExit", 1u)) pmask |= 0x10u;
                    comp_nat->pointer_handler_mask = pmask;
                    if (pmask != 0u) {
                        comp_nat->is_pointer_handler = true;
                    }
                }
                // Check Canvas after lazy-resolving UIModule class handles as well.
                if (comp_nat->class_id == 114 && has_m("get_overrideSorting", 0u)) {
                    comp_nat->class_id = 223;
                    self->cls_canvas_ = actual_cls;
                } else if (comp_nat->class_id == 114 && has_m("get_ignoreParentGroups", 0u)) {
                    comp_nat->class_id = 225;
                    self->cls_canvas_group_ = actual_cls;
                } else if (comp_nat->class_id == 114 && has_m("get_hasPopInstruction", 0u)) {
                    comp_nat->class_id = 222;
                    self->cls_canvas_renderer_ = actual_cls;
                }
            }
        }
        auto promote_transform_to_rect = [&](NativeAssetObject* rt_nat) {
            NativeAssetObject* old_tr = go_nat->transform;
            if (!old_tr || old_tr == rt_nat) {
                go_nat->transform = rt_nat;
                return;
            }
            rt_nat->local_position = old_tr->local_position;
            rt_nat->local_rotation = old_tr->local_rotation;
            rt_nat->local_scale = old_tr->local_scale;
            rt_nat->parent = old_tr->parent;
            if (old_tr->parent) {
                for (auto*& ch : old_tr->parent->children) {
                    if (ch == old_tr) ch = rt_nat;
                }
            }
            rt_nat->children = old_tr->children;
            for (auto* ch : rt_nat->children) {
                if (ch) ch->parent = rt_nat;
            }
            old_tr->parent = nullptr;
            old_tr->children.clear();
            go_nat->components.erase(
                std::remove(go_nat->components.begin(), go_nat->components.end(), old_tr),
                go_nat->components.end());
            go_nat->transform = rt_nat;
        };
        if (comp_nat->class_id == 224 && go_nat->transform && go_nat->transform != comp_nat) {
            // Unity replaces a GameObject's Transform with RectTransform when added at runtime
            // (e.g. TMP_Dropdown creating Blocker via new GameObject("Blocker")).
            promote_transform_to_rect(comp_nat);
        }
        comp_nat->owner_go = go_nat;
        comp_nat->scene_handle = go_nat->scene_handle;
        comp_nat->dont_destroy_on_load = go_nat->dont_destroy_on_load;
        go_nat->components.push_back(comp_nat);
        // Unity UGUI components require RectTransform on their GameObject. When a script calls
        // go.AddComponent<Image>() / AddComponent<Canvas>() / AddComponent<CanvasRenderer>() on a
        // fresh `new GameObject()`, promote the plain Transform (class_id == 4) to RectTransform
        // so subsequent `go.GetComponent<RectTransform>()` / `(RectTransform)go.transform` succeeds.
        const bool needs_rect_tr =
            (comp_nat->ui_has_graphic || comp_nat->ui_has_text || comp_nat->class_id == 222 ||
             comp_nat->class_id == 223 || comp_nat->class_id == 225);
        if (needs_rect_tr && (!go_nat->transform || go_nat->transform->class_id == 4)) {
            if (self->cls_rect_transform_ == PROSCENIA_VM_HANDLE_NULL) {
                self->cls_rect_transform_ = self->resolve_class(
                    h, "UnityEngine.CoreModule", "UnityEngine", "RectTransform");
            }
            if (self->cls_rect_transform_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
                proscenia_vm_object_t rt_obj = PROSCENIA_VM_HANDLE_NULL;
                char rt_err_buf[128] = {};
                proscenia_error_buf_t rt_err{rt_err_buf, sizeof(rt_err_buf)};
                if (h->vtable->create_object(h, self->cls_rect_transform_, &rt_obj, &rt_err) ==
                        PROSCENIA_SCRIPT_OK &&
                    rt_obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* rt_nat =
                        self->attach_native(h, rt_obj, 224, go_nat->name_utf8);
                    rt_nat->owner_go = go_nat;
                    rt_nat->scene_handle = go_nat->scene_handle;
                    rt_nat->dont_destroy_on_load = go_nat->dont_destroy_on_load;
                    promote_transform_to_rect(rt_nat);
                    go_nat->components.insert(go_nat->components.begin(), rt_nat);
                }
            }
        }
        // Unity UGUI Graphic subclasses carry [RequireComponent(typeof(CanvasRenderer))].
        // Native AddComponent creates CanvasRenderer implicitly when missing so Graphic.canvasRenderer
        // (and Toggle/CrossFadeAlpha/SetColor) works on dynamically constructed UI hierarchies.
        if ((comp_nat->ui_has_graphic || comp_nat->ui_has_text) &&
            self->cls_canvas_renderer_ != PROSCENIA_VM_HANDLE_NULL && h->vtable->create_object) {
            bool has_cr = false;
            for (const auto* existing : go_nat->components) {
                if (existing && existing->class_id == 222) {
                    has_cr = true;
                    break;
                }
            }
            if (!has_cr) {
                proscenia_vm_object_t cr_obj = PROSCENIA_VM_HANDLE_NULL;
                char cr_err_buf[128] = {};
                proscenia_error_buf_t cr_err{cr_err_buf, sizeof(cr_err_buf)};
                if (h->vtable->create_object(h, self->cls_canvas_renderer_, &cr_obj, &cr_err) ==
                        PROSCENIA_SCRIPT_OK &&
                    cr_obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* cr_nat =
                        self->attach_native(h, cr_obj, 222, go_nat->name_utf8);
                    cr_nat->owner_go = go_nat;
                    go_nat->components.push_back(cr_nat);
                }
            }
        }
        // Per Unity GameObject.AddComponent docs, Awake() and OnEnable() execute synchronously
        // when adding a MonoBehaviour to an active GameObject.
        if (comp_nat->class_id == 114 && !go_nat->is_prefab_template &&
            is_go_hierarchy_active(go_nat) && comp_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->resolve_handle && h->vtable->get_object_class && h->vtable->find_method &&
            h->vtable->invoke_method) {
            proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t ccls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, comp_nat->gc_handle, &cobj) == PROSCENIA_SCRIPT_OK &&
                cobj != PROSCENIA_VM_HANDLE_NULL &&
                h->vtable->get_object_class(h, cobj, &ccls) == PROSCENIA_SCRIPT_OK &&
                ccls != PROSCENIA_VM_HANDLE_NULL) {
                auto invoke_lc = [&](const char* mname) {
                    proscenia_vm_method_t lm = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->find_method(h, ccls, mname, 0u, &lm) == PROSCENIA_SCRIPT_OK &&
                        lm != PROSCENIA_VM_HANDLE_NULL) {
                        char ebuf[256] = {};
                        proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
                        if (h->vtable->invoke_method(h, lm, cobj, 0u, nullptr, nullptr, &eb) !=
                            PROSCENIA_SCRIPT_OK) {
                            log_message(LogLevel::Warning,
                                        std::string("AddComponent.") + mname + " warning: " + ebuf);
                        }
                    }
                };
                if (!comp_nat->awake_called) {
                    comp_nat->awake_called = true;
                    invoke_lc("Awake");
                }
                if (comp_nat->enabled && !comp_nat->on_enable_called &&
                    is_go_hierarchy_active(go_nat)) {
                    comp_nat->on_enable_called = true;
                    invoke_lc("OnEnable");
                }
            }
        }
        if (comp_nat->class_id == 223 && !go_nat->is_prefab_template &&
            is_go_hierarchy_active(go_nat)) {
            self->notify_canvas_hierarchy_changed(h, go_nat);
        }
        if (comp_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res) {
            if (return_object && h->vtable->resolve_handle) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, comp_nat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                    out_res->as.obj = obj;
                }
            } else if (!return_object && h->vtable->get_gc_handle_intptr) {
                void* gc_ptr = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, comp_nat->gc_handle, &gc_ptr) ==
                    PROSCENIA_SCRIPT_OK) {
                    out_res->as.ptr = gc_ptr;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_destroy = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        if (auto* nat = self->find_native_mut(cached); nat && !nat->is_prefab_template &&
                                                       !nat->destroyed) {
            const float delay =
                (argc >= 2 && argv[1].kind == PROSCENIA_VAL_F32 && argv[1].as.f32 > 0.0f)
                    ? argv[1].as.f32
                    : 0.0f;
            self->pending_destroys_.push_back({nat, delay});
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_destroy_immediate = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        if (auto* nat = self->find_native_mut(cached)) {
            self->destroy_native_object(h, nat);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_dont_destroy_on_load = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
            self->mark_dont_destroy_on_load(nat);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_compatible_fmt = [](void*, proscenia_script_host_t*, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 =
                (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32))
                    ? argv[0].as.i32
                    : 8; // R8G8B8A8_UNorm
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_gfx_device_type = [](void*, proscenia_script_host_t*, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
#if defined(__APPLE__)
            out_res->as.i32 = 16; // GraphicsDeviceType.Metal
#elif defined(__ANDROID__) && defined(PROSCENIA_HAS_GLES)
            out_res->as.i32 = 11; // GraphicsDeviceType.OpenGLES3
#else
            out_res->as.i32 = 4; // GraphicsDeviceType.Null
#endif
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_vendor = [](void*, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
#if defined(__APPLE__)
        static const char16_t kV[] = u"Apple";
        constexpr int32_t kLen = 5;
#elif defined(__ANDROID__)
        static const char16_t kV[] = u"Android";
        constexpr int32_t kLen = 7;
#else
        static const char16_t kV[] = u"Proscenia";
        constexpr int32_t kLen = 9;
#endif
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = kV;
            span->length = kLen;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_gpu_name_str = [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                                   proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (!out_res) return PROSCENIA_SCRIPT_OK;
        out_res->kind = PROSCENIA_VAL_OBJECT;
        out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        if (h && h->vtable && h->vtable->create_string) {
#if defined(__APPLE__)
            constexpr const char* kGpu = "Apple Metal";
#elif defined(__ANDROID__) && defined(PROSCENIA_HAS_GLES)
            constexpr const char* kGpu = "Android GLES 3.0";
#else
            constexpr const char* kGpu = "Proscenia Null";
#endif
            proscenia_vm_object_t s = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_string(h, {kGpu, std::strlen(kGpu)}, &s, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = s;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_gpu_name = [](void*, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const char16_t kN[] = u"Proscenia Metal";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = kN;
            span->length = 12;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_gpu_ver = [](void*, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const char16_t kVer[] = u"Metal";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = kVer;
            span->length = 5;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_shader_level = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                   proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 50;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_max_tex_size = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                   proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 16384;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_format_supported = [](void*, proscenia_script_host_t*, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto bindings_free = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        // OutStringMarshaller calls Free() on ManagedSpanWrapper buffers; Proscenia owns those
        // UTF-16 buffers inside NativeAssetObject / UnityObjectBridge.
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_get_transform_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* tr = !nat ? nullptr
                              : nat->transform ? nat->transform
                              : (nat->class_id == 4 || nat->class_id == 224) ? nat
                              : (nat->owner_go ? nat->owner_go->transform : nullptr);
        if (tr && tr->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, tr->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_get_transform = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        const auto* nat = self->find_native(cached);
        const auto* owner = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        const auto* tr = owner ? owner->transform : nullptr;
        if (tr && tr->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, tr->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto comp_get_game_object = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            !h->vtable->get_field_ptr || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* cached = nullptr;
        (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        const auto* nat = self->find_native(cached);
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        if (go && go->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, go->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto comp_get_game_object_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        if (go && go->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, go->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_find = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_UTF8_VIEW ||
            !argv[0].as.utf8.data || argv[0].as.utf8.length == 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string_view path(argv[0].as.utf8.data, argv[0].as.utf8.length);
        const bool from_root = (path.front() == '/');
        if (from_root) {
            path.remove_prefix(1);
            if (path.empty()) return PROSCENIA_SCRIPT_OK;
        }
        const size_t slash = path.find('/');
        const std::string_view first =
            (slash == std::string_view::npos) ? path : path.substr(0, slash);
        const std::string_view rest =
            (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
        const std::u16string rest_u16 = rest.empty() ? std::u16string{} : utf8_to_utf16_basic(rest);
        const NativeAssetObject* found = nullptr;
        for (const auto& up : self->objects_) {
            const auto* go = up.get();
            if (!go || go->class_id != 1 || go->is_prefab_template) continue;
            if (!is_go_hierarchy_active(go)) continue;
            if (from_root && go->transform && go->transform->parent != nullptr) continue;
            if (go->name_utf8 != first) continue;
            if (rest.empty()) {
                found = go;
                break;
            }
            if (go->transform) {
                if (const auto* tr =
                        UnityObjectBridge::find_relative_transform(go->transform, rest_u16, true)) {
                    if (tr->owner_go && is_go_hierarchy_active(tr->owner_go)) {
                        found = tr->owner_go;
                        break;
                    }
                }
            }
        }
        if (found && found->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle &&
            out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, found->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_find_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_UTF8_VIEW ||
            !argv[0].as.utf8.data || argv[0].as.utf8.length == 0) {
            return PROSCENIA_SCRIPT_OK;
        }
        std::string_view path(argv[0].as.utf8.data, argv[0].as.utf8.length);
        const bool from_root = (path.front() == '/');
        if (from_root) {
            path.remove_prefix(1);
            if (path.empty()) return PROSCENIA_SCRIPT_OK;
        }
        const size_t slash = path.find('/');
        const std::string_view first =
            (slash == std::string_view::npos) ? path : path.substr(0, slash);
        const std::string_view rest =
            (slash == std::string_view::npos) ? std::string_view{} : path.substr(slash + 1);
        const std::u16string rest_u16 = rest.empty() ? std::u16string{} : utf8_to_utf16_basic(rest);
        const NativeAssetObject* found = nullptr;
        for (const auto& up : self->objects_) {
            const auto* go = up.get();
            if (!go || go->class_id != 1 || go->is_prefab_template) continue;
            if (!is_go_hierarchy_active(go)) continue;
            if (from_root && go->transform && go->transform->parent != nullptr) continue;
            if (go->name_utf8 != first) continue;
            if (rest.empty()) {
                found = go;
                break;
            }
            if (go->transform) {
                if (const auto* tr =
                        UnityObjectBridge::find_relative_transform(go->transform, rest_u16, true)) {
                    if (tr->owner_go && is_go_hierarchy_active(tr->owner_go)) {
                        found = tr->owner_go;
                        break;
                    }
                }
            }
        }
        if (found && found->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->get_gc_handle_intptr && out_res) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, found->gc_handle, &p) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_send_message = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 ||
            !h->vtable->resolve_handle || !h->vtable->get_object_class ||
            !h->vtable->find_method || !h->vtable->invoke_method) {
            return PROSCENIA_SCRIPT_OK;
        }
        const std::string mname = uwr_read_span_or_str(argv[1]);
        if (mname.empty()) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        const NativeAssetObject* nat = self->find_native(cached);
        if (!nat) return PROSCENIA_SCRIPT_OK;
        const NativeAssetObject* go =
            (nat->class_id == 1) ? nat : nat->owner_go;
        if (!go || go->class_id != 1) return PROSCENIA_SCRIPT_OK;
        const bool has_val =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT && argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL);
        const size_t n_comp = go->components.size();
        for (size_t i = 0; i < n_comp; ++i) {
            const NativeAssetObject* comp = go->components[i];
            if (!comp || comp->class_id != 114 || comp->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_class_t cls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, comp->gc_handle, &obj) != PROSCENIA_SCRIPT_OK || !obj ||
                h->vtable->get_object_class(h, obj, &cls) != PROSCENIA_SCRIPT_OK || !cls) {
                continue;
            }
            proscenia_vm_method_t m = PROSCENIA_VM_HANDLE_NULL;
            char ebuf[256] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            if (has_val && h->vtable->find_method(h, cls, mname.c_str(), 1u, &m) == PROSCENIA_SCRIPT_OK &&
                m != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_value_t av = argv[2];
                (void)h->vtable->invoke_method(h, m, obj, 1u, &av, nullptr, &eb);
            } else if (h->vtable->find_method(h, cls, mname.c_str(), 0u, &m) == PROSCENIA_SCRIPT_OK &&
                       m != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->invoke_method(h, m, obj, 0u, nullptr, nullptr, &eb);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_set_active = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
        if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
            h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
        }
        if (auto* nat = self->find_native_mut(cached)) {
            const bool was_active = is_go_hierarchy_active(nat);
            const bool new_self = (argv[1].as.b != 0);
            nat->active_self = new_self;
            const bool now_active = is_go_hierarchy_active(nat);
            if (!was_active && now_active && !nat->is_prefab_template) {
                // Match Unity GameObject.SetActive(true): invoke Awake/OnEnable synchronously
                // when a GameObject becomes active in the hierarchy (only if scene behaviours
                // have already begun initial wake, or safe unconditionally since flags guard
                // against duplicate calls).
                wake_go_subtree_on_activate(h, nat, 0);
            } else if (was_active && !now_active) {
                disable_go_subtree_on_deactivate(h, nat, 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_get_active = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool active = true;
        if (self && h && argc >= 1) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (const auto* nat = self->find_native(cached)) {
                active = nat->active_self;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = active ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_parent = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t*,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto get_nat = [&](const proscenia_value_t& v) -> NativeAssetObject* {
            void* cached = (v.kind == PROSCENIA_VAL_PTR) ? v.as.ptr : nullptr;
            if (!cached && v.kind == PROSCENIA_VAL_OBJECT && v.as.obj && h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &cached);
            }
            return self->find_native_mut(cached);
        };
        NativeAssetObject* child = get_nat(argv[0]);
        NativeAssetObject* new_parent = get_nat(argv[1]);
        // Unity Transform.SetParent(parent, worldPositionStays) and set_parent default to true.
        const bool world_pos_stays =
            (argc < 3) || (argv[2].kind != PROSCENIA_VAL_BOOL) || (argv[2].as.b != 0);
        if (child && child != new_parent) {
            NativeAssetObject* old_parent = child->parent;
            const bool adjust_rt = world_pos_stays && old_parent != new_parent &&
                                   child->class_id == 224 && old_parent &&
                                   old_parent->class_id == 224 && new_parent &&
                                   new_parent->class_id == 224;
            Vec2 old_world_pos{0.0f, 0.0f};
            Vec2 old_world_scale{1.0f, 1.0f};
            if (adjust_rt) {
                RectTransformHelper::calc_world_pivot(self, child, old_world_pos, old_world_scale);
            }
            if (child->parent) {
                auto& siblings = child->parent->children;
                siblings.erase(std::remove(siblings.begin(), siblings.end(), child), siblings.end());
            }
            child->parent = new_parent;
            if (new_parent) {
                new_parent->children.push_back(child);
            }
            if (adjust_rt) {
                Vec2 new_parent_pos{0.0f, 0.0f};
                Vec2 new_parent_scale{1.0f, 1.0f};
                RectTransformHelper::calc_world_pivot(self, new_parent, new_parent_pos,
                                                      new_parent_scale);
                const float inv_sx =
                    (std::fabs(new_parent_scale.x) > 1e-6f) ? (1.0f / new_parent_scale.x) : 1.0f;
                const float inv_sy =
                    (std::fabs(new_parent_scale.y) > 1e-6f) ? (1.0f / new_parent_scale.y) : 1.0f;
                const Vec2 new_local{(old_world_pos.x - new_parent_pos.x) * inv_sx,
                                     (old_world_pos.y - new_parent_pos.y) * inv_sy};
                const Vec2 new_aref = RectTransformHelper::calc_anchor_ref(self, child);
                child->local_position.x = new_local.x;
                child->local_position.y = new_local.y;
                child->anchored_position.x = new_local.x - new_aref.x;
                child->anchored_position.y = new_local.y - new_aref.y;
                child->local_scale.x = old_world_scale.x * inv_sx;
                child->local_scale.y = old_world_scale.y * inv_sy;
            }
            if (old_parent != new_parent && child->owner_go &&
                !child->owner_go->is_prefab_template && !child->owner_go->destroyed &&
                is_go_hierarchy_active(child->owner_go)) {
                auto has_canvas_ancestor = [](const NativeAssetObject* tr) -> bool {
                    for (const NativeAssetObject* cur = tr; cur; cur = cur->parent) {
                        if (!cur->owner_go) continue;
                        for (const auto* c : cur->owner_go->components) {
                            if (c && c->class_id == 223) return true;
                        }
                    }
                    return false;
                };
                const bool notify_canvas =
                    (child->class_id == 224) || has_canvas_ancestor(old_parent) ||
                    has_canvas_ancestor(new_parent);
                self->notify_transform_parent_changed(h, child->owner_go);
                if (notify_canvas && !child->owner_go->destroyed &&
                    is_go_hierarchy_active(child->owner_go)) {
                    self->notify_canvas_hierarchy_changed(h, child->owner_go);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_detach_children = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                for (auto* ch : nat->children) {
                    if (ch) ch->parent = nullptr;
                }
                nat->children.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_sibling_index = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* tr = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (tr->parent) {
                    auto& sibs = tr->parent->children;
                    auto it = std::find(sibs.begin(), sibs.end(), tr);
                    if (it != sibs.end()) {
                        sibs.erase(it);
                        const int32_t idx = std::max<int32_t>(0, argv[1].as.i32);
                        const size_t pos =
                            std::min<size_t>(static_cast<size_t>(idx), sibs.size());
                        sibs.insert(sibs.begin() + static_cast<std::ptrdiff_t>(pos), tr);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_as_first_sibling = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* tr = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (tr->parent) {
                    auto& sibs = tr->parent->children;
                    auto it = std::find(sibs.begin(), sibs.end(), tr);
                    if (it != sibs.end()) {
                        sibs.erase(it);
                        sibs.insert(sibs.begin(), tr);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_as_last_sibling = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            if (auto* tr = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                if (tr->parent) {
                    auto& sibs = tr->parent->children;
                    auto it = std::find(sibs.begin(), sibs.end(), tr);
                    if (it != sibs.end()) {
                        sibs.erase(it);
                        sibs.push_back(tr);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_local_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            Vec3 pos{};
            bool ok = false;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(&pos, argv[1].as.ptr, sizeof(Vec3));
                ok = true;
            } else if (argv[1].kind == PROSCENIA_VAL_VEC3) {
                pos = Vec3{argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
                ok = true;
            }
            if (ok) {
                if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                    nat->local_position = pos;
                    if (nat->class_id == 224) {
                        const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, nat);
                        nat->anchored_position.x = nat->local_position.x - aref.x;
                        nat->anchored_position.y = nat->local_position.y - aref.y;
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_local_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            Vec3 pos = Vec3::zero();
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                pos = nat->local_position;
                if (nat->class_id == 224) {
                    const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, nat);
                    pos.x = aref.x + nat->anchored_position.x;
                    pos.y = aref.y + nat->anchored_position.y;
                }
            }
            std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct TransformWorldOps {
        struct Mat4 {
            double m[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            static Mat4 trs(const Vec3& t, const Quat& q, const Vec3& s) noexcept {
                const double qx = q.x, qy = q.y, qz = q.z, qw = q.w;
                const double xx = qx * qx, yy = qy * qy, zz = qz * qz;
                const double xy = qx * qy, xz = qx * qz, yz = qy * qz;
                const double wx = qw * qx, wy = qw * qy, wz = qw * qz;
                const double sx = s.x, sy = s.y, sz = s.z;
                Mat4 out{};
                out.m[0] = (1.0 - 2.0 * (yy + zz)) * sx;
                out.m[1] = (2.0 * (xy + wz)) * sx;
                out.m[2] = (2.0 * (xz - wy)) * sx;
                out.m[4] = (2.0 * (xy - wz)) * sy;
                out.m[5] = (1.0 - 2.0 * (xx + zz)) * sy;
                out.m[6] = (2.0 * (yz + wx)) * sy;
                out.m[8] = (2.0 * (xz + wy)) * sz;
                out.m[9] = (2.0 * (yz - wx)) * sz;
                out.m[10] = (1.0 - 2.0 * (xx + yy)) * sz;
                out.m[12] = t.x;
                out.m[13] = t.y;
                out.m[14] = t.z;
                out.m[15] = 1.0;
                return out;
            }
            static Mat4 mul(const Mat4& a, const Mat4& b) noexcept {
                Mat4 out{};
                for (int col = 0; col < 4; ++col) {
                    for (int row = 0; row < 4; ++row) {
                        double sum = 0.0;
                        for (int k = 0; k < 4; ++k) {
                            sum += a.m[k * 4 + row] * b.m[col * 4 + k];
                        }
                        out.m[col * 4 + row] = sum;
                    }
                }
                return out;
            }
            void transform_point(double px, double py, double pz, double& ox, double& oy,
                                 double& oz) const noexcept {
                ox = m[0] * px + m[4] * py + m[8] * pz + m[12];
                oy = m[1] * px + m[5] * py + m[9] * pz + m[13];
                oz = m[2] * px + m[6] * py + m[10] * pz + m[14];
            }
        };
        static Quat q_norm(const Quat& q) noexcept {
            const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
            if (len <= 1e-6f) return Quat::identity();
            const float inv = 1.0f / len;
            return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
        }
        static Quat q_conj(const Quat& q) noexcept { return {-q.x, -q.y, -q.z, q.w}; }
        static Quat q_mul(const Quat& a, const Quat& b) noexcept {
            return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                    a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                    a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                    a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
        }
        static Vec3 q_rot(const Quat& q, const Vec3& v) noexcept {
            const float tx = 2.0f * (q.y * v.z - q.z * v.y);
            const float ty = 2.0f * (q.z * v.x - q.x * v.z);
            const float tz = 2.0f * (q.x * v.y - q.y * v.x);
            return {v.x + q.w * tx + (q.y * tz - q.z * ty),
                    v.y + q.w * ty + (q.z * tx - q.x * tz),
                    v.z + q.w * tz + (q.x * ty - q.y * tx)};
        }
        static Mat4 invert_affine(const Mat4& m) noexcept {
            // Column-major affine matrix [A, t; 0, 1] -> [A^-1, -A^-1 * t; 0, 1].
            const double a00 = m.m[0], a10 = m.m[1], a20 = m.m[2];
            const double a01 = m.m[4], a11 = m.m[5], a21 = m.m[6];
            const double a02 = m.m[8], a12 = m.m[9], a22 = m.m[10];
            const double c00 = a11 * a22 - a12 * a21;
            const double c01 = -(a10 * a22 - a12 * a20);
            const double c02 = a10 * a21 - a11 * a20;
            const double det = a00 * c00 + a01 * c01 + a02 * c02;
            Mat4 inv{};
            if (std::fabs(det) < 1e-18) {
                inv.m[12] = -m.m[12];
                inv.m[13] = -m.m[13];
                inv.m[14] = -m.m[14];
                return inv;
            }
            const double inv_det = 1.0 / det;
            const double c10 = -(a01 * a22 - a02 * a21);
            const double c11 = a00 * a22 - a02 * a20;
            const double c12 = -(a00 * a21 - a01 * a20);
            const double c20 = a01 * a12 - a02 * a11;
            const double c21 = -(a00 * a12 - a02 * a10);
            const double c22 = a00 * a11 - a01 * a10;
            // A^-1 = adj(A) / det = C^T / det (stored column-major).
            inv.m[0] = c00 * inv_det;
            inv.m[1] = c01 * inv_det;
            inv.m[2] = c02 * inv_det;
            inv.m[4] = c10 * inv_det;
            inv.m[5] = c11 * inv_det;
            inv.m[6] = c12 * inv_det;
            inv.m[8] = c20 * inv_det;
            inv.m[9] = c21 * inv_det;
            inv.m[10] = c22 * inv_det;
            const double tx = m.m[12], ty = m.m[13], tz = m.m[14];
            inv.m[12] = -(inv.m[0] * tx + inv.m[4] * ty + inv.m[8] * tz);
            inv.m[13] = -(inv.m[1] * tx + inv.m[5] * ty + inv.m[9] * tz);
            inv.m[14] = -(inv.m[2] * tx + inv.m[6] * ty + inv.m[10] * tz);
            inv.m[15] = 1.0;
            return inv;
        }
        static void compute_matrix(const UnityObjectBridge* self, const NativeAssetObject* tr,
                                   Mat4& out_l2w, Quat& out_q_world, int depth = 0) noexcept {
            out_l2w = Mat4{};
            out_q_world = Quat::identity();
            if (!tr || depth > 8) return;
            if (tr->class_id == 1) tr = tr->transform;
            if (!tr) return;

            const NativeAssetObject* chain[64]{};
            int n = 0;
            const bool is_rt = (tr->class_id == 224);
            for (const auto* cur = tr; cur && n < 64; cur = cur->parent) {
                if (is_rt && cur->class_id != 224) break;
                chain[n++] = cur;
                if (RectTransformHelper::is_root_screen_canvas(cur)) break;
            }
            Mat4 m{};
            Quat q_acc = Quat::identity();
            for (int i = n - 1; i >= 0; --i) {
                const auto* cur = chain[i];
                Vec3 lt = cur->local_position;
                Quat lr = q_norm(cur->local_rotation);
                const Vec3 ls = RectTransformHelper::effective_local_scale(self, cur);
                if (cur->class_id == 224) {
                    if (RectTransformHelper::is_root_screen_canvas(cur)) {
                        lt = Vec3{0.0f, 0.0f, cur->local_position.z};
                        if (cur->owner_go) {
                            for (const auto* c : cur->owner_go->components) {
                                if (c && c->class_id == 223 && c->enabled) {
                                    if (c->canvas_render_mode == 1 && c->canvas_world_camera) {
                                        const auto* cam = c->canvas_world_camera;
                                        Mat4 cam_l2w{};
                                        Quat cam_q = Quat::identity();
                                        if (cam->owner_go && cam->owner_go->transform) {
                                            compute_matrix(self, cam->owner_go->transform, cam_l2w,
                                                           cam_q, depth + 1);
                                        }
                                        const Vec3 cam_fwd = q_rot(cam_q, Vec3{0.0f, 0.0f, 1.0f});
                                        const float dist =
                                            std::max(0.01f, c->canvas_plane_distance);
                                        lt = Vec3{static_cast<float>(cam_l2w.m[12]) +
                                                      cam_fwd.x * dist,
                                                  static_cast<float>(cam_l2w.m[13]) +
                                                      cam_fwd.y * dist,
                                                  static_cast<float>(cam_l2w.m[14]) +
                                                      cam_fwd.z * dist};
                                        lr = cam_q;
                                    }
                                    break;
                                }
                            }
                        }
                    } else if (cur->parent && cur->parent->class_id == 224) {
                        const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, cur);
                        lt = Vec3{aref.x + cur->anchored_position.x,
                                  aref.y + cur->anchored_position.y, cur->local_position.z};
                    }
                }
                m = Mat4::mul(m, Mat4::trs(lt, lr, ls));
                q_acc = q_norm(q_mul(q_acc, lr));
            }
            out_l2w = m;
            out_q_world = q_acc;
        }
    };
    auto tr_set_vec3 = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                Vec3 pos{};
                std::memcpy(&pos, argv[1].as.ptr, sizeof(Vec3));
                if (nat->class_id == 224) {
                    Vec3 new_local = pos;
                    if (!RectTransformHelper::is_root_screen_canvas(nat) && nat->parent &&
                        nat->parent->class_id == 224) {
                        TransformWorldOps::Mat4 p_l2w{};
                        Quat p_q = Quat::identity();
                        TransformWorldOps::compute_matrix(self, nat->parent, p_l2w, p_q);
                        const TransformWorldOps::Mat4 p_w2l = TransformWorldOps::invert_affine(p_l2w);
                        double lx = 0.0, ly = 0.0, lz = 0.0;
                        p_w2l.transform_point(pos.x, pos.y, pos.z, lx, ly, lz);
                        new_local = Vec3{static_cast<float>(lx), static_cast<float>(ly),
                                         static_cast<float>(lz)};
                    }
                    const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, nat);
                    nat->local_position = new_local;
                    nat->anchored_position.x = new_local.x - aref.x;
                    nat->anchored_position.y = new_local.y - aref.y;
                } else if (nat->parent) {
                    TransformWorldOps::Mat4 p_l2w{};
                    Quat p_q = Quat::identity();
                    TransformWorldOps::compute_matrix(self, nat->parent, p_l2w, p_q);
                    const TransformWorldOps::Mat4 p_w2l = TransformWorldOps::invert_affine(p_l2w);
                    double lx = 0.0, ly = 0.0, lz = 0.0;
                    p_w2l.transform_point(pos.x, pos.y, pos.z, lx, ly, lz);
                    nat->local_position = Vec3{static_cast<float>(lx), static_cast<float>(ly),
                                               static_cast<float>(lz)};
                } else {
                    nat->local_position = pos;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_vec3 = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        Vec3 pos = Vec3::zero();
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                TransformWorldOps::Mat4 l2w{};
                Quat qw = Quat::identity();
                TransformWorldOps::compute_matrix(self, nat, l2w, qw);
                pos = Vec3{static_cast<float>(l2w.m[12]), static_cast<float>(l2w.m[13]),
                           static_cast<float>(l2w.m[14])};
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {pos.x, pos.y, pos.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_quat = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::memcpy(&nat->local_rotation, argv[1].as.ptr, sizeof(Quat));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_quat = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            const Quat rot = nat ? nat->local_rotation : Quat::identity();
            std::memcpy(argv[1].as.ptr, &rot, sizeof(Quat));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_world_quat = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                Quat target{};
                std::memcpy(&target, argv[1].as.ptr, sizeof(Quat));
                target = TransformWorldOps::q_norm(target);
                if (nat->parent && !RectTransformHelper::is_root_screen_canvas(nat) &&
                    !(nat->class_id == 224 && nat->parent->class_id != 224)) {
                    TransformWorldOps::Mat4 p_l2w{};
                    Quat p_q = Quat::identity();
                    TransformWorldOps::compute_matrix(self, nat->parent, p_l2w, p_q);
                    nat->local_rotation = TransformWorldOps::q_norm(
                        TransformWorldOps::q_mul(TransformWorldOps::q_conj(p_q), target));
                } else {
                    nat->local_rotation = target;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_world_quat = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            Quat rot = Quat::identity();
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                TransformWorldOps::Mat4 l2w{};
                TransformWorldOps::compute_matrix(self, nat, l2w, rot);
            }
            std::memcpy(argv[1].as.ptr, &rot, sizeof(Quat));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_set_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                std::memcpy(&nat->local_scale, argv[1].as.ptr, sizeof(Vec3));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            const Vec3 sc =
                nat ? RectTransformHelper::effective_local_scale(self, nat) : Vec3::one();
            std::memcpy(argv[1].as.ptr, &sc, sizeof(Vec3));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_lossy_scale = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec3 sc = Vec3::one();
        if (self && h) {
            const auto* cur = self->find_native(extract_native_ptr(h, argv[0]));
            if (cur && cur->class_id == 1) cur = cur->transform;
            int guard = 0;
            while (cur && guard++ < 256) {
                const Vec3 ls = RectTransformHelper::effective_local_scale(self, cur);
                sc.x *= ls.x;
                sc.y *= ls.y;
                sc.z *= ls.z;
                cur = cur->parent;
            }
        }
        std::memcpy(argv[1].as.ptr, &sc, sizeof(Vec3));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_child_count = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t cnt = 0;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                cnt = static_cast<int32_t>(nat->children.size());
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = cnt;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_child_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 2 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        const int32_t idx = argv[1].as.i32;
        if (!nat || idx < 0 || static_cast<size_t>(idx) >= nat->children.size()) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ch = nat->children[static_cast<size_t>(idx)];
        if (ch && ch->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, ch->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_child = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const int32_t idx = argv[1].as.i32;
        if (!nat || idx < 0 || static_cast<size_t>(idx) >= nat->children.size()) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* ch = nat->children[static_cast<size_t>(idx)];
        if (ch && ch->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, ch->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_sibling_index = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t idx = 0;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
                nat && nat->parent) {
                for (size_t i = 0; i < nat->parent->children.size(); ++i) {
                    if (nat->parent->children[i] == nat) {
                        idx = static_cast<int32_t>(i);
                        break;
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_root_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1 || !h->vtable->resolve_handle || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* cur = self->find_native(extract_native_ptr(h, argv[0]));
        int guard = 0;
        while (cur && cur->parent && guard++ < 256) {
            cur = cur->parent;
        }
        if (cur && cur->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, cur->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_root = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || !h->vtable->get_gc_handle_intptr || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* cur = self->find_native(extract_native_ptr(h, argv[0]));
        int guard = 0;
        while (cur && cur->parent && guard++ < 256) {
            cur = cur->parent;
        }
        if (cur && cur->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, cur->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct TransformFindHelper {
        static const NativeAssetObject* find(const UnityObjectBridge* self,
                                             proscenia_script_host_t* h, uint32_t argc,
                                             const proscenia_value_t* argv) {
            if (!self || !h || argc < 2) return nullptr;
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            const auto* cur = self->find_native(cached);
            if (cur && cur->class_id == 1) cur = cur->transform;
            if (!cur) return nullptr;

            std::u16string path;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    path.assign(u16, u16 + static_cast<size_t>(span->length));
                }
            } else if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data &&
                       argv[1].as.utf8.length > 0) {
                path = utf8_to_utf16_basic(
                    std::string_view(argv[1].as.utf8.data, argv[1].as.utf8.length));
            }
            const bool active_only =
                (argc >= 3 && (argv[2].kind == PROSCENIA_VAL_BOOL ? argv[2].as.b != 0
                                                               : argv[2].as.i32 != 0));
            return UnityObjectBridge::find_relative_transform(cur, path, active_only);
        }
    };
    auto tr_find_relative_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        const auto* found = TransformFindHelper::find(self, h, argc, argv);
        if (found && found->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, found->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_find_relative_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        const auto* found = TransformFindHelper::find(self, h, argc, argv);
        if (found && found->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle &&
            out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, found->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_world_to_local = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        float m[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h) {
            const auto* tr = self->find_native(extract_native_ptr(h, argv[0]));
            TransformWorldOps::Mat4 l2w{};
            Quat qw = Quat::identity();
            TransformWorldOps::compute_matrix(self, tr, l2w, qw);
            const TransformWorldOps::Mat4 w2l = TransformWorldOps::invert_affine(l2w);
            for (int i = 0; i < 16; ++i) m[i] = static_cast<float>(w2l.m[i]);
        }
        std::memcpy(argv[1].as.ptr, m, sizeof(m));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_inverse_transform_point = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t*,
                                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 3 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr ||
            argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec3 pt{};
        std::memcpy(&pt, argv[1].as.ptr, sizeof(pt));
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h) {
            const auto* tr = self->find_native(extract_native_ptr(h, argv[0]));
            TransformWorldOps::Mat4 l2w{};
            Quat qw = Quat::identity();
            TransformWorldOps::compute_matrix(self, tr, l2w, qw);
            const TransformWorldOps::Mat4 w2l = TransformWorldOps::invert_affine(l2w);
            double ox = 0.0, oy = 0.0, oz = 0.0;
            w2l.transform_point(pt.x, pt.y, pt.z, ox, oy, oz);
            pt = Vec3{static_cast<float>(ox), static_cast<float>(oy), static_cast<float>(oz)};
        }
        std::memcpy(argv[2].as.ptr, &pt, sizeof(pt));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_transform_point = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 3 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr ||
            argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        Vec3 pt{};
        std::memcpy(&pt, argv[1].as.ptr, sizeof(pt));
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h) {
            const auto* tr = self->find_native(extract_native_ptr(h, argv[0]));
            TransformWorldOps::Mat4 l2w{};
            Quat qw = Quat::identity();
            TransformWorldOps::compute_matrix(self, tr, l2w, qw);
            double ox = 0.0, oy = 0.0, oz = 0.0;
            l2w.transform_point(pt.x, pt.y, pt.z, ox, oy, oz);
            pt = Vec3{static_cast<float>(ox), static_cast<float>(oy), static_cast<float>(oz)};
        }
        std::memcpy(argv[2].as.ptr, &pt, sizeof(pt));
        return PROSCENIA_SCRIPT_OK;
    };
    struct TransformDirOps {
        static proscenia_script_status_t apply(void* ud, proscenia_script_host_t* h, uint32_t argc,
                                               const proscenia_value_t* argv, bool inverse,
                                               bool with_scale) {
            if (argc < 3 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr ||
                argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
                return PROSCENIA_SCRIPT_OK;
            }
            Vec3 v{};
            std::memcpy(&v, argv[1].as.ptr, sizeof(v));
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && h) {
                const auto* tr = self->find_native(extract_native_ptr(h, argv[0]));
                if (tr && tr->class_id == 1) tr = tr->transform;
                if (tr) {
                    TransformWorldOps::Mat4 l2w{};
                    Quat q_world = Quat::identity();
                    TransformWorldOps::compute_matrix(self, tr, l2w, q_world);
                    if (with_scale) {
                        const TransformWorldOps::Mat4 m = inverse ? TransformWorldOps::invert_affine(l2w) : l2w;
                        const double ox = m.m[0] * v.x + m.m[4] * v.y + m.m[8] * v.z;
                        const double oy = m.m[1] * v.x + m.m[5] * v.y + m.m[9] * v.z;
                        const double oz = m.m[2] * v.x + m.m[6] * v.y + m.m[10] * v.z;
                        v = Vec3{static_cast<float>(ox), static_cast<float>(oy),
                                 static_cast<float>(oz)};
                    } else {
                        if (inverse) q_world = TransformWorldOps::q_conj(q_world);
                        v = TransformWorldOps::q_rot(q_world, v);
                    }
                }
            }
            std::memcpy(argv[2].as.ptr, &v, sizeof(v));
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t transform_dir(void* ud, proscenia_script_host_t* h,
                                                       uint32_t argc, const proscenia_value_t* argv,
                                                       proscenia_value_t*, proscenia_error_buf_t*) {
            return apply(ud, h, argc, argv, false, false);
        }
        static proscenia_script_status_t inv_transform_dir(void* ud, proscenia_script_host_t* h,
                                                           uint32_t argc,
                                                           const proscenia_value_t* argv,
                                                           proscenia_value_t*,
                                                           proscenia_error_buf_t*) {
            return apply(ud, h, argc, argv, true, false);
        }
        static proscenia_script_status_t transform_vec(void* ud, proscenia_script_host_t* h,
                                                       uint32_t argc, const proscenia_value_t* argv,
                                                       proscenia_value_t*, proscenia_error_buf_t*) {
            return apply(ud, h, argc, argv, false, true);
        }
        static proscenia_script_status_t inv_transform_vec(void* ud, proscenia_script_host_t* h,
                                                           uint32_t argc,
                                                           const proscenia_value_t* argv,
                                                           proscenia_value_t*,
                                                           proscenia_error_buf_t*) {
            return apply(ud, h, argc, argv, true, true);
        }
    };
    auto tr_get_local_to_world = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Column-major 4x4 matrix (UnityEngine.Matrix4x4).
        float m[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h) {
            const auto* tr = self->find_native(extract_native_ptr(h, argv[0]));
            TransformWorldOps::Mat4 l2w{};
            Quat qw = Quat::identity();
            TransformWorldOps::compute_matrix(self, tr, l2w, qw);
            for (int i = 0; i < 16; ++i) m[i] = static_cast<float>(l2w.m[i]);
        }
        std::memcpy(argv[1].as.ptr, m, sizeof(m));
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_is_child_of = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        uint8_t is_child = 0;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        auto extract_nat = [&](const proscenia_value_t& v) -> const NativeAssetObject* {
            void* p = (v.kind == PROSCENIA_VAL_PTR) ? v.as.ptr : nullptr;
            if (!p && v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL && h &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &p);
            }
            return (self && p) ? self->find_native(p) : nullptr;
        };
        if (self && argc >= 2) {
            const NativeAssetObject* cur = extract_nat(argv[0]);
            const NativeAssetObject* target = extract_nat(argv[1]);
            if (cur && cur->class_id == 1) cur = cur->transform;
            if (target && target->class_id == 1) target = target->transform;
            for (int depth = 0; cur && target && depth < 64; ++depth) {
                if (cur == target) {
                    is_child = 1;
                    break;
                }
                cur = cur->parent;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = is_child;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_parent_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* p = nat ? nat->parent : nullptr;
        if (p && p->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->resolve_handle && out_res) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, p->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto tr_get_parent_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(argv[0].as.ptr);
        const auto* p = nat ? nat->parent : nullptr;
        if (p && p->gc_handle != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr &&
            out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, p->gc_handle, &ptr) == PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto profiler_create_marker = [](void*, proscenia_script_host_t*, uint32_t,
                                     const proscenia_value_t*, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        static uint8_t kDummyMarker[64] = {};
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = kDummyMarker;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto profiler_recorder_create = [](void*, proscenia_script_host_t*, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            uint64_t h = 1u;
            std::memcpy(argv[3].as.ptr, &h, sizeof(h));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto image_conversion_encode_png = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        // Unity 6000.x:
        //   EncodeToPNG_Injected(IntPtr tex, out BlittableArrayWrapper ret)
        //   EncodeToJPG_Injected(IntPtr tex, int quality, out BlittableArrayWrapper ret)
        BlittableArrayWrapper* out_blit_wrap =
            (argc >= 2 && argv[argc - 1].kind == PROSCENIA_VAL_PTR && argv[argc - 1].as.ptr != nullptr)
                ? static_cast<BlittableArrayWrapper*>(argv[argc - 1].as.ptr)
                : nullptr;
        if (!out_blit_wrap && !h->vtable->create_byte_array) return PROSCENIA_SCRIPT_OK;
        const auto* tex = self->find_native(extract_native_ptr(h, argv[0]));
        if (!tex || tex->rt_width <= 0 || tex->rt_height <= 0) return PROSCENIA_SCRIPT_OK;
        const uint32_t w = static_cast<uint32_t>(std::min<int32_t>(tex->rt_width, 2048));
        const uint32_t ht = static_cast<uint32_t>(std::min<int32_t>(tex->rt_height, 2048));
        const size_t need = static_cast<size_t>(w) * static_cast<size_t>(ht) * 4u;
        std::vector<uint8_t> fallback;
        const uint8_t* rgba = nullptr;
        bool bottom_up = false;
        if (tex->rt_width == static_cast<int32_t>(w) &&
            tex->rt_height == static_cast<int32_t>(ht) && tex->runtime_rgba.size() >= need) {
            rgba = tex->runtime_rgba.data();
            bottom_up = tex->runtime_rgba_bottom_up;
        } else {
            fallback.assign(need, 0u);
            rgba = fallback.data();
        }
        const bool is_jpeg = (argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32);
        const int32_t jpeg_quality = is_jpeg ? std::clamp(argv[1].as.i32, 1, 100) : 75;
        std::vector<uint8_t> png;
        if (is_jpeg) {
            (void)encode_rgba8_jpg(rgba, w, ht, bottom_up, jpeg_quality, png);
        } else {
            (void)encode_rgba8_png(rgba, w, ht, bottom_up, png);
        }
        // Unity 6000.x EncodeToPNG_Injected / EncodeToJPG_Injected out BlittableArrayWrapper
        if (out_blit_wrap) {
            self->last_encoded_png_ = std::move(png);
            out_blit_wrap->data =
                self->last_encoded_png_.empty() ? nullptr : self->last_encoded_png_.data();
            out_blit_wrap->size = static_cast<int32_t>(self->last_encoded_png_.size());
            out_blit_wrap->update_flags = self->last_encoded_png_.empty() ? 0 : 1;
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (!png.empty() &&
            h->vtable->create_byte_array(h, png.data(), png.size(), &arr, out_err) ==
                PROSCENIA_SCRIPT_OK &&
            out_res) {
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto image_conversion_load_image = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool ok = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 2) {
            auto* tex = self->find_native_mut(extract_native_ptr(h, argv[0]));
            const void* data = nullptr;
            size_t len = 0u;
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                // Unity 6000.x LoadImage_Injected(IntPtr tex, ref ManagedSpanWrapper data, bool markNonReadable)
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
                if (span->begin && span->length > 0) {
                    data = span->begin;
                    len = static_cast<size_t>(span->length);
                }
            } else if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                       argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_array_data) {
                size_t esz = 0u;
                if (h->vtable->get_array_data(h, argv[1].as.obj, &data, &len, &esz) !=
                        PROSCENIA_SCRIPT_OK ||
                    esz != 1u) {
                    data = nullptr;
                    len = 0u;
                }
            }
            if (tex && data && len > 0u) {
                uint32_t w = 0, ht = 0;
                std::vector<uint8_t> rgba;
                const bool decoded =
                    self->image_decode_cb_
                        ? self->image_decode_cb_(static_cast<const uint8_t*>(data), len, w, ht, rgba)
                        : decode_image_rgba8(static_cast<const uint8_t*>(data), len, w, ht, rgba);
                if (decoded && w > 0 && ht > 0 && rgba.size() == static_cast<size_t>(w) * ht * 4u) {
                    tex->rt_width = static_cast<int32_t>(w);
                    tex->rt_height = static_cast<int32_t>(ht);
                    tex->runtime_rgba = std::move(rgba);
                    tex->runtime_rgba_bottom_up = false;
                    ++tex->runtime_tex_gen;
                    const bool mark_non_readable =
                        argc >= 3 &&
                        ((argv[2].kind == PROSCENIA_VAL_BOOL && argv[2].as.b != 0) ||
                         (argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 != 0));
                    if (mark_non_readable && tex->class_id == 28) {
                        bridge_detail::mark_runtime_texture_non_readable(
                            self, tex->instance_id, tex->runtime_tex_gen);
                    } else {
                        bridge_detail::clear_runtime_texture_non_readable(self, tex->instance_id);
                    }
                    ok = true;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cam_zero_i64 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                           proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_instantiate_async = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_PTR) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Clone GameObject/Component prefabs (never mutate prefab templates in-place, otherwise
        // destroying the first instance destroys the prefab template and breaks subsequent
        // InstantiateAsync calls on scene transitions).
        NativeAssetObject* orig = self->find_native_mut(argv[0].as.ptr);
        const int32_t count =
            (argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32 && argv[1].as.i32 > 0)
                ? std::min<int32_t>(argv[1].as.i32, 64)
                : 1;
        std::vector<NativeAssetObject*> clones;
        if (orig && !orig->destroyed) {
            clones.reserve(static_cast<size_t>(count));
            for (int32_t ci = 0; ci < count; ++ci) {
                NativeAssetObject* inst = orig;
                if (orig->class_id == 1 || orig->owner_go) {
                    char cbuf[256] = {};
                    proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                    inst = self->clone_hierarchy(h, orig, nullptr, &cerr);
                } else {
                    mark_hierarchy_prefab(inst, false);
                    self->awaken_hierarchy_immediate(h, inst);
                }
                if (inst) clones.push_back(inst);
            }
        }
        const auto op_cls = self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine",
                                                "AsyncInstantiateOperation");
        if (op_cls == PROSCENIA_VM_HANDLE_NULL || !h->vtable->create_object) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_object_t op_obj = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object(h, op_cls, &op_obj, out_err) != PROSCENIA_SCRIPT_OK ||
            op_obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* op_nat = self->attach_native(h, op_obj, 0, "AsyncInstantiateOperation");
        op_nat->owner_go = clones.empty() ? nullptr : clones[0];
        if (!clones.empty() && h->vtable->resolve_handle && h->vtable->set_field_object &&
            h->vtable->create_object_array) {
            std::vector<proscenia_vm_object_t> clone_objs;
            clone_objs.reserve(clones.size());
            proscenia_vm_class_t elem_cls =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Object");
            for (NativeAssetObject* inst : clones) {
                if (!inst || inst->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                proscenia_vm_object_t co = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, inst->gc_handle, &co) == PROSCENIA_SCRIPT_OK &&
                    co != PROSCENIA_VM_HANDLE_NULL) {
                    if (clone_objs.empty() && h->vtable->get_object_class) {
                        proscenia_vm_class_t actual_cls = PROSCENIA_VM_HANDLE_NULL;
                        if (h->vtable->get_object_class(h, co, &actual_cls) ==
                                PROSCENIA_SCRIPT_OK &&
                            actual_cls != PROSCENIA_VM_HANDLE_NULL) {
                            elem_cls = actual_cls;
                        }
                    }
                    clone_objs.push_back(co);
                }
            }
            if (!clone_objs.empty()) {
                proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object_array(h, elem_cls, clone_objs.data(),
                                                   clone_objs.size(), &arr, out_err) ==
                        PROSCENIA_SCRIPT_OK &&
                    arr != PROSCENIA_VM_HANDLE_NULL) {
                    (void)h->vtable->set_field_object(h, op_obj, "m_Result", arr);
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = op_nat;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto resources_find_shader = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                    const proscenia_value_t*, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || !h->vtable->create_object || !h->vtable->get_gc_handle_intptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->builtin_shader_gc_ == PROSCENIA_VM_HANDLE_NULL) {
            const auto cls_sh =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Shader");
            if (cls_sh != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_sh, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* sh = self->attach_native(h, obj, 48, "FallbackShader");
                    self->builtin_shader_gc_ = sh->gc_handle;
                }
            }
        }
        if (self->builtin_shader_gc_ != PROSCENIA_VM_HANDLE_NULL && out_res) {
            void* ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, self->builtin_shader_gc_, &ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto resources_load_async_inj = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                       const proscenia_value_t*, proscenia_value_t* out_res,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Unity's managed Resources.LoadAsync stores m_Path/m_Type on the ResourceRequest and
        // delegates GetResult() to Resources.Load(m_Path, m_Type). Return a live AsyncOperation
        // native token so AsyncOperation.InternalSetManagedObject wires completion properly.
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self || !h) return PROSCENIA_SCRIPT_OK;
        NativeAssetObject* op_nat = self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0, "ResourceRequest");
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = op_nat;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto async_op_is_done = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool done = true;
        if (self && h && argc >= 1) {
            if (const auto* nat = self->find_native(uwr_extract_ptr(h, argv[0]))) {
                done = nat->async_op_done;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = done ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto async_op_progress = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float progress = 1.0f;
        if (self && h && argc >= 1) {
            if (const auto* nat = self->find_native(uwr_extract_ptr(h, argv[0]))) {
                progress = nat->async_op_progress;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = progress;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto async_op_get_allow_act = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool allow = true;
        if (self && h && argc >= 1) {
            if (const auto* nat = self->find_native(uwr_extract_ptr(h, argv[0]))) {
                allow = nat->async_op_allow_activation;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = allow ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto async_op_set_allow_act = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 2) {
            if (auto* nat = self->find_native_mut(uwr_extract_ptr(h, argv[0]))) {
                nat->async_op_allow_activation = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto async_op_get_priority = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t prio = 0;
        if (self && h && argc >= 1) {
            if (const auto* nat = self->find_native(uwr_extract_ptr(h, argv[0]))) {
                prio = nat->async_op_priority;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = prio;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto async_op_set_priority = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 2) {
            if (auto* nat = self->find_native_mut(uwr_extract_ptr(h, argv[0]))) {
                nat->async_op_priority = argv[1].as.i32;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto async_op_destroy = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* ptr = uwr_extract_ptr(h, argv[0]);
        if (auto* nat = self->find_native_mut(ptr); nat && !nat->destroyed) {
            self->destroy_native_object(h, nat);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto resources_unload_asset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t*,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        if (auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
            nat && !nat->destroyed) {
            std::vector<uint8_t>().swap(nat->runtime_rgba);
            ++nat->runtime_tex_gen;
            if ((nat->class_id == 28 || nat->class_id == 84 || nat->class_id == 21) &&
                self->texture_destroyed_cb_) {
                self->texture_destroyed_cb_(*nat);
            }
            if (nat->class_id == 83) {
                self->clip_pcm_samples_.erase(nat);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto resources_unload_unused = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (h && h->vtable && h->vtable->collect_garbage) {
            (void)h->vtable->collect_garbage(h, 1);
        }
        release_allocator_memory();
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            if (self && h && h->vtable && h->vtable->create_object) {
                const auto cls_op =
                    self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "AsyncOperation");
                if (cls_op != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->create_object(h, cls_op, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                        obj != PROSCENIA_VM_HANDLE_NULL) {
                        NativeAssetObject* op_nat =
                            self->attach_native(h, obj, 0, "UnloadUnusedAssetsOperation");
                        if (h->vtable->set_field_ptr) {
                            (void)h->vtable->set_field_ptr(h, obj, "m_Ptr", op_nat);
                        }
                        out_res->as.obj = obj;
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto resources_unload_unused_inj = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                          const proscenia_value_t*, proscenia_value_t* out_res,
                                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (h && h->vtable && h->vtable->collect_garbage) {
            (void)h->vtable->collect_garbage(h, 1);
        }
        release_allocator_memory();
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr =
                (self && h)
                    ? self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0,
                                          "UnloadUnusedAssetsOperation")
                    : nullptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto resources_find_all = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || !h->vtable->create_object_array) {
            return PROSCENIA_SCRIPT_OK;
        }
        const proscenia_vm_object_t req_type =
            (argc >= 1 && argv[0].kind == PROSCENIA_VAL_OBJECT) ? argv[0].as.obj
                                                             : PROSCENIA_VM_HANDLE_NULL;
        std::vector<proscenia_vm_object_t> matches;
        if (h->vtable->resolve_handle) {
            for (const auto& nat : self->objects_) {
                if (!nat || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                    obj == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                if (req_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                    int32_t ok = 0;
                    if (h->vtable->is_instance_of_type(h, obj, req_type, &ok) != PROSCENIA_SCRIPT_OK ||
                        !ok) {
                        continue;
                    }
                }
                matches.push_back(obj);
            }
        }
        const auto cls_uobj =
            self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Object");
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, cls_uobj, matches.data(), matches.size(), &arr,
                                           out_err) == PROSCENIA_SCRIPT_OK &&
            out_res) {
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto nis_set_has_dev_cb = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self) {
            self->nis_state_.has_device_cb =
                (argc >= 1 && argv[0].kind == PROSCENIA_VAL_BOOL && argv[0].as.b != 0);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto nis_get_current_time = [](void*, proscenia_script_host_t*, uint32_t,
                                   const proscenia_value_t*, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            out_res->as.f64 = UnityObjectBridge::nis_current_time_sec();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto nis_update = [](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                         proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const bool trace_in = (std::getenv("PROSCENIA_TRACE_INPUT") != nullptr);
        if (trace_in) {
            std::fprintf(stderr, "[NIS] icall NativeInputSystem::Update called\n");
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self) self->pump_native_input(h);
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_zero_f64 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F64;
            out_res->as.f64 = 0.0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_poll_freq = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 60.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_alloc_id = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->next_instance_id_++ : 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_ioctl = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                          proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = -1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto input_f32_one = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 1.0f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_malloc = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (argc < 2) return PROSCENIA_SCRIPT_OK;
        const int64_t size = (argv[0].kind == PROSCENIA_VAL_I64) ? argv[0].as.i64
                             : (argv[0].kind == PROSCENIA_VAL_U64) ? static_cast<int64_t>(argv[0].as.u64)
                             : (argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32
                             : (argv[0].kind == PROSCENIA_VAL_U32) ? static_cast<int64_t>(argv[0].as.u32)
                                                                   : 0;
        if (size <= 0) return PROSCENIA_SCRIPT_OK;
        const int32_t raw_align =
            (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32
            : (argv[1].kind == PROSCENIA_VAL_U32) ? static_cast<int32_t>(argv[1].as.u32)
                                                  : 16;
        size_t align = static_cast<size_t>(raw_align > 0 ? raw_align : 16);
        if (align < sizeof(void*)) align = sizeof(void*);
        // Round up to next power of two for posix_memalign.
        size_t p2 = sizeof(void*);
        while (p2 < align && p2 < 4096u) p2 <<= 1u;
        void* ptr = nullptr;
        if (posix_memalign(&ptr, p2, static_cast<size_t>(size)) == 0 && ptr) {
            std::memset(ptr, 0, static_cast<size_t>(size));
            if (out_res) out_res->as.ptr = ptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_free = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                          proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            std::free(argv[0].as.ptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_memclear = [](void*, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const int64_t len = (argv[1].kind == PROSCENIA_VAL_I64) ? argv[1].as.i64
                                : (argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32
                                                                      : 0;
            if (len > 0) std::memset(argv[0].as.ptr, 0, static_cast<size_t>(len));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_memcpy = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const int64_t len = (argv[2].kind == PROSCENIA_VAL_I64) ? argv[2].as.i64
                                : (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32
                                                                      : 0;
            if (len > 0) {
                std::memcpy(argv[0].as.ptr, argv[1].as.ptr, static_cast<size_t>(len));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_memset = [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
                            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const int64_t len = (argv[2].kind == PROSCENIA_VAL_I64) ? argv[2].as.i64
                                : (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32
                                                                      : 0;
            if (len > 0) {
                std::memset(argv[0].as.ptr, static_cast<int>(argv[1].as.u32 & 0xFFu),
                            static_cast<size_t>(len));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_memcmp = [](void*, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t cmp = 0;
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const int64_t len = (argv[2].kind == PROSCENIA_VAL_I64) ? argv[2].as.i64
                                : (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32
                                                                      : 0;
            if (len > 0) {
                cmp = static_cast<int32_t>(
                    std::memcmp(argv[0].as.ptr, argv[1].as.ptr, static_cast<size_t>(len)));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = cmp;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto unsafe_memmove = [](void*, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const int64_t len = (argv[2].kind == PROSCENIA_VAL_I64) ? argv[2].as.i64
                                : (argv[2].kind == PROSCENIA_VAL_I32) ? argv[2].as.i32
                                                                      : 0;
            if (len > 0) {
                std::memmove(argv[0].as.ptr, argv[1].as.ptr, static_cast<size_t>(len));
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto async_op_set_managed = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR ||
            argv[1].kind != PROSCENIA_VAL_OBJECT || argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* op_nat = self->find_native_mut(argv[0].as.ptr);
        const proscenia_vm_object_t op_obj = argv[1].as.obj;
        if (op_nat && op_nat->owner_go && op_nat->owner_go->gc_handle != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->resolve_handle && h->vtable->create_object_array &&
            h->vtable->set_field_object) {
            proscenia_vm_object_t orig_obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, op_nat->owner_go->gc_handle, &orig_obj) ==
                    PROSCENIA_SCRIPT_OK &&
                orig_obj != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_class_t elem_cls =
                    self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Object");
                if (h->vtable->get_object_class) {
                    proscenia_vm_class_t actual_cls = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->get_object_class(h, orig_obj, &actual_cls) == PROSCENIA_SCRIPT_OK &&
                        actual_cls != PROSCENIA_VM_HANDLE_NULL) {
                        elem_cls = actual_cls;
                    }
                }
                proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object_array(h, elem_cls, &orig_obj, 1u, &arr, out_err) ==
                        PROSCENIA_SCRIPT_OK &&
                    arr != PROSCENIA_VM_HANDLE_NULL) {
                    (void)h->vtable->set_field_object(h, op_obj, "m_Result", arr);
                }
            }
        }
        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->retain_handle &&
            h->vtable->retain_handle(h, op_obj, 0, &gh) == PROSCENIA_SCRIPT_OK &&
            gh != PROSCENIA_VM_HANDLE_NULL) {
            for (auto& sl : self->pending_scene_loads_) {
                if (sl.op_native == op_nat && sl.op_gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                    sl.op_gc_handle = gh;
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            self->pending_async_ops_.push_back({op_nat, gh});
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct SceneIcallHelpers {
        static std::string read_arg_utf8(proscenia_script_host_t* h, const proscenia_value_t& v) {
            if (v.kind == PROSCENIA_VAL_UTF8_VIEW) {
                return std::string(v.as.utf8.data ? v.as.utf8.data : "", v.as.utf8.length);
            }
            if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                return read_managed_string_utf8(h, v.as.obj, 1024u);
            }
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(v.as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    std::string out;
                    out.reserve(static_cast<size_t>(span->length));
                    for (int32_t i = 0; i < span->length; ++i) {
                        const uint32_t ch = u16[i];
                        if (ch < 0x80u) out.push_back(static_cast<char>(ch));
                        else if (ch < 0x800u) {
                            out.push_back(static_cast<char>(0xC0u | (ch >> 6u)));
                            out.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
                        } else {
                            out.push_back(static_cast<char>(0xE0u | (ch >> 12u)));
                            out.push_back(static_cast<char>(0x80u | ((ch >> 6u) & 0x3Fu)));
                            out.push_back(static_cast<char>(0x80u | (ch & 0x3Fu)));
                        }
                    }
                    return out;
                }
            }
            return std::string{};
        }
        static void make_async_op(UnityObjectBridge* self, proscenia_script_host_t* h,
                                  NativeAssetObject* op_nat, bool return_ptr,
                                  proscenia_value_t* out_res, proscenia_error_buf_t* out_err,
                                  proscenia_vm_gc_handle_t* out_gc) {
            if (out_gc) *out_gc = PROSCENIA_VM_HANDLE_NULL;
            if (return_ptr) {
                if (out_res) {
                    out_res->kind = PROSCENIA_VAL_PTR;
                    out_res->as.ptr = op_nat;
                }
                return;
            }
            if (!out_res) return;
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            if (!self || !h || !h->vtable || !h->vtable->create_object || !op_nat) return;
            const auto cls_op =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "AsyncOperation");
            if (cls_op == PROSCENIA_VM_HANDLE_NULL) return;
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, cls_op, &obj, out_err) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL) {
                if (h->vtable->set_field_ptr) {
                    (void)h->vtable->set_field_ptr(h, obj, "m_Ptr", op_nat);
                }
                if (out_gc && h->vtable->retain_handle) {
                    (void)h->vtable->retain_handle(h, obj, 0, out_gc);
                }
                out_res->as.obj = obj;
            }
        }
        static void write_handle(uint32_t out_arg_idx, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 int32_t handle) {
            if (argc > out_arg_idx && argv[out_arg_idx].kind == PROSCENIA_VAL_PTR &&
                argv[out_arg_idx].as.ptr) {
                std::memcpy(argv[out_arg_idx].as.ptr, &handle, sizeof(handle));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = handle;
            }
        }
        static void write_str(proscenia_script_host_t* h, uint32_t span_arg_idx, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              const std::string& utf8, const std::u16string& utf16,
                              proscenia_error_buf_t* out_err) {
            if (argc > span_arg_idx && argv[span_arg_idx].kind == PROSCENIA_VAL_PTR &&
                argv[span_arg_idx].as.ptr) {
                auto* span = static_cast<ManagedSpanWrapper*>(argv[span_arg_idx].as.ptr);
                span->begin = utf16.empty() ? nullptr : utf16.data();
                span->length = static_cast<int32_t>(utf16.size());
            } else if (out_res) {
                if (h && h->vtable && h->vtable->create_string) {
                    proscenia_vm_object_t sobj = PROSCENIA_VM_HANDLE_NULL;
                    const proscenia_utf8_view_t view{utf8.c_str(), utf8.size()};
                    if (h->vtable->create_string(h, view, &sobj, out_err) == PROSCENIA_SCRIPT_OK) {
                        out_res->kind = PROSCENIA_VAL_OBJECT;
                        out_res->as.obj = sobj;
                        return;
                    }
                }
                out_res->kind = PROSCENIA_VAL_UTF8_VIEW;
                out_res->as.utf8.data = utf8.c_str();
                out_res->as.utf8.length = utf8.size();
            }
        }
    };
    auto sm_load_async = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const bool return_ptr = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR);
        if (out_res) {
            if (return_ptr) {
                out_res->kind = PROSCENIA_VAL_PTR;
                out_res->as.ptr = nullptr;
            } else {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
        }
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        const std::string req_name = SceneIcallHelpers::read_arg_utf8(h, argv[0]);
        const int32_t req_index = argv[1].as.i32;
        int32_t load_mode = 0;
        if (argc >= 3) {
            if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                std::memcpy(&load_mode, argv[2].as.ptr, sizeof(int32_t));
            } else if (argv[2].kind == PROSCENIA_VAL_VEC2) {
                std::memcpy(&load_mode, &argv[2].as.v2.x, sizeof(int32_t));
            } else if (argv[2].kind == PROSCENIA_VAL_I32 || argv[2].kind == PROSCENIA_VAL_U32) {
                load_mode = argv[2].as.i32;
            }
        }
        const bool must_complete_next = (argc >= 4 && argv[3].as.b != 0);

        int32_t target_idx = -1;
        std::string target_name;
        std::string target_path;
        std::string target_file;
        if (!self->resolve_build_scene(req_name, req_index, target_idx, target_name, target_path,
                                       target_file)) {
            log_message(LogLevel::Warning,
                        "[SCENE] LoadSceneAsync scene not found: name='" + req_name +
                            "' buildIndex=" + std::to_string(req_index));
            return PROSCENIA_SCRIPT_OK;
        }
        NativeAssetObject* op_nat =
            self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0, "LoadSceneOperation");
        op_nat->async_op_done = false;
        op_nat->async_op_progress = 0.0f;
        op_nat->async_op_allow_activation = true;
        proscenia_vm_gc_handle_t op_gc = PROSCENIA_VM_HANDLE_NULL;
        SceneIcallHelpers::make_async_op(self, h, op_nat, return_ptr, out_res, out_err, &op_gc);
        UnityObjectBridge::PendingSceneLoad req{};
        req.target_build_index = target_idx;
        req.target_scene_name = std::move(target_name);
        req.target_scene_path = std::move(target_path);
        req.target_file_name = std::move(target_file);
        req.load_mode = load_mode;
        req.must_complete_next_frame = must_complete_next;
        req.op_native = op_nat;
        req.op_gc_handle = op_gc;
        log_message(LogLevel::Info,
                    "[SCENE] queued name=" + req.target_scene_name +
                        " file=" + req.target_file_name +
                        " build_index=" + std::to_string(req.target_build_index) +
                        " mode=" + std::to_string(req.load_mode));
        self->pending_scene_loads_.push_back(std::move(req));
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_unload_async = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const bool return_ptr = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR);
        if (!self || !h) return PROSCENIA_SCRIPT_OK;
        const std::string req_name =
            (argc >= 1) ? SceneIcallHelpers::read_arg_utf8(h, argv[0]) : std::string{};
        const int32_t req_index = (argc >= 2) ? argv[1].as.i32 : -1;
        int32_t target_idx = -1;
        std::string target_name, target_path, target_file;
        int32_t unload_handle = 0;
        if (self->resolve_build_scene(req_name, req_index, target_idx, target_name, target_path,
                                      target_file)) {
            for (const auto& entry : self->loaded_scenes_) {
                if (entry.build_index == target_idx ||
                    (!target_name.empty() && entry.name == target_name)) {
                    unload_handle = entry.handle;
                    break;
                }
            }
        }
        if (unload_handle > 0) {
            self->unload_scene_by_handle(h, unload_handle);
        }
        NativeAssetObject* op_nat =
            self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0, "UnloadSceneOperation");
        op_nat->async_op_done = true;
        op_nat->async_op_progress = 1.0f;
        proscenia_vm_gc_handle_t op_gc = PROSCENIA_VM_HANDLE_NULL;
        SceneIcallHelpers::make_async_op(self, h, op_nat, return_ptr, out_res, out_err, &op_gc);
        if (op_gc != PROSCENIA_VM_HANDLE_NULL) {
            self->pending_async_ops_.push_back({op_nat, op_gc});
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_scene_count = [](void* ud, proscenia_script_host_t*, uint32_t,
                                 const proscenia_value_t*, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 =
                self ? static_cast<int32_t>(self->loaded_scenes_.size()) : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_num_in_build = [](void* ud, proscenia_script_host_t*, uint32_t,
                                  const proscenia_value_t*, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = (self && self->assets_)
                                  ? static_cast<int32_t>(self->assets_->build_scenes().size())
                                  : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_active = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t h_id = self ? self->active_scene_handle_ : 0;
        SceneIcallHelpers::write_handle(0u, argc, argv, out_res, h_id);
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_set_active = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool ok = false;
        if (self && argc >= 1) {
            int32_t target_h = 0;
            if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(&target_h, argv[0].as.ptr, sizeof(int32_t));
            } else {
                target_h = argv[0].as.i32;
            }
            if (self->find_loaded_scene(target_h)) {
                const int32_t prev = self->active_scene_handle_;
                self->active_scene_handle_ = target_h;
                ok = true;
                if (prev != target_h) {
                    self->invoke_scene_manager_callbacks(h, target_h, 1, prev, target_h);
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_scene_at = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t h_id = 0;
        if (self && argc >= 1) {
            const int32_t idx = argv[0].as.i32;
            if (idx >= 0 && static_cast<size_t>(idx) < self->loaded_scenes_.size()) {
                h_id = self->loaded_scenes_[static_cast<size_t>(idx)].handle;
            }
        }
        SceneIcallHelpers::write_handle(1u, argc, argv, out_res, h_id);
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_scene_by_name = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t h_id = 0;
        if (self && argc >= 1) {
            const std::string q = to_lower_ascii(SceneIcallHelpers::read_arg_utf8(h, argv[0]));
            for (const auto& entry : self->loaded_scenes_) {
                if (to_lower_ascii(entry.name) == q || to_lower_ascii(entry.path) == q ||
                    to_lower_ascii(entry.file_name) == q) {
                    h_id = entry.handle;
                    break;
                }
            }
        }
        SceneIcallHelpers::write_handle(1u, argc, argv, out_res, h_id);
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_get_scene_by_build_idx = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t h_id = 0;
        if (self && argc >= 1) {
            const int32_t bidx = argv[0].as.i32;
            for (const auto& entry : self->loaded_scenes_) {
                if (entry.build_index == bidx) {
                    h_id = entry.handle;
                    break;
                }
            }
        }
        SceneIcallHelpers::write_handle(1u, argc, argv, out_res, h_id);
        return PROSCENIA_SCRIPT_OK;
    };
    auto sm_move_go_to_scene = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto* go = self->find_native_mut(extract_native_ptr(h, argv[0]));
        int32_t target_h = 0;
        if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(&target_h, argv[1].as.ptr, sizeof(int32_t));
        } else {
            target_h = argv[1].as.i32;
        }
        if (go && self->find_loaded_scene(target_h)) {
            std::unordered_set<NativeAssetObject*> visited;
            auto assign = [&](auto&& fn, NativeAssetObject* cur, int depth) -> void {
                if (!cur || depth > 32 || !visited.insert(cur).second) return;
                cur->dont_destroy_on_load = false;
                cur->scene_handle = target_h;
                for (auto* c : cur->components) {
                    if (!c) continue;
                    c->dont_destroy_on_load = false;
                    c->scene_handle = target_h;
                }
                if (cur->transform) {
                    for (auto* ch : cur->transform->children) {
                        if (ch && ch->owner_go) fn(fn, ch->owner_go, depth + 1);
                    }
                }
            };
            assign(assign, go, 0);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto scene_is_valid = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t h_id = (argc >= 1) ? argv[0].as.i32 : 0;
        const bool valid = (self && self->find_loaded_scene(h_id) != nullptr);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = valid ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto scene_get_name = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t h_id = (argc >= 1) ? argv[0].as.i32 : 0;
        static const std::string kEmpty;
        static const std::u16string kEmpty16;
        const auto* entry = self ? self->find_loaded_scene(h_id) : nullptr;
        SceneIcallHelpers::write_str(h, 1u, argc, argv, out_res, entry ? entry->name : kEmpty,
                                     entry ? entry->name_utf16 : kEmpty16, out_err);
        return PROSCENIA_SCRIPT_OK;
    };
    auto scene_get_path = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t h_id = (argc >= 1) ? argv[0].as.i32 : 0;
        static const std::string kEmpty;
        static const std::u16string kEmpty16;
        const auto* entry = self ? self->find_loaded_scene(h_id) : nullptr;
        SceneIcallHelpers::write_str(h, 1u, argc, argv, out_res, entry ? entry->path : kEmpty,
                                     entry ? entry->path_utf16 : kEmpty16, out_err);
        return PROSCENIA_SCRIPT_OK;
    };
    auto scene_get_build_index = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t h_id = (argc >= 1) ? argv[0].as.i32 : 0;
        const auto* entry = self ? self->find_loaded_scene(h_id) : nullptr;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = entry ? entry->build_index : -1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto scene_get_is_loaded = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t h_id = (argc >= 1) ? argv[0].as.i32 : 0;
        const auto* entry = self ? self->find_loaded_scene(h_id) : nullptr;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (entry && entry->is_loaded) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto scene_get_root_count = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t h_id = (argc >= 1) ? argv[0].as.i32 : 0;
        int32_t count = 0;
        if (self && h_id > 0) {
            for (const auto& obj : self->objects_) {
                if (!obj || obj->destroyed || obj->is_prefab_template || obj->class_id != 1) {
                    continue;
                }
                if (obj->scene_handle == h_id && (!obj->transform || !obj->transform->parent)) {
                    ++count;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = count;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto scene_get_root_gos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t*,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || argv[1].kind != PROSCENIA_VAL_OBJECT ||
            argv[1].as.obj == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const int32_t h_id = argv[0].as.i32;
        if (h_id <= 0 || !h->vtable || !h->vtable->resolve_handle || !h->vtable->find_method ||
            !h->vtable->get_object_class || !h->vtable->invoke_method) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_class_t list_cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_clear = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_add = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->get_object_class(h, argv[1].as.obj, &list_cls) != PROSCENIA_SCRIPT_OK ||
            list_cls == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        (void)h->vtable->find_method(h, list_cls, "Clear", 0u, &m_clear);
        (void)h->vtable->find_method(h, list_cls, "Add", 1u, &m_add);
        if (m_clear != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->invoke_method(h, m_clear, argv[1].as.obj, 0u, nullptr, nullptr,
                                           nullptr);
        }
        if (m_add == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
        for (const auto& obj : self->objects_) {
            if (!obj || obj->destroyed || obj->is_prefab_template || obj->class_id != 1) continue;
            if (obj->scene_handle != h_id) continue;
            if (obj->transform && obj->transform->parent) continue;
            if (obj->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
            proscenia_vm_object_t go_obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, obj->gc_handle, &go_obj) == PROSCENIA_SCRIPT_OK &&
                go_obj != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_value_t arg{};
                arg.kind = PROSCENIA_VAL_OBJECT;
                arg.as.obj = go_obj;
                (void)h->vtable->invoke_method(h, m_add, argv[1].as.obj, 1u, &arg, nullptr,
                                               nullptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto su_get_path_by_index = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int32_t idx = (argc >= 1) ? argv[0].as.i32 : -1;
        std::string path;
        if (self && self->assets_ && idx >= 0 &&
            static_cast<size_t>(idx) < self->assets_->build_scenes().size()) {
            path = self->assets_->build_scenes()[static_cast<size_t>(idx)];
        }
        if (self) {
            self->last_scene_query_utf16_ = utf8_to_utf16_basic(path);
            SceneIcallHelpers::write_str(h, 1u, argc, argv, out_res, path,
                                         self->last_scene_query_utf16_, out_err);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto su_get_index_by_path = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t idx = -1;
        if (self && argc >= 1) {
            const std::string q = SceneIcallHelpers::read_arg_utf8(h, argv[0]);
            std::string nm, pt, fl;
            if (!self->resolve_build_scene(q, -1, idx, nm, pt, fl)) {
                idx = -1;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = idx;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_get_scene = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t h_id = self && self->active_scene_handle_ > 0 ? self->active_scene_handle_ : 1;
        if (self && h && argc >= 1) {
            if (const auto* go = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (go->scene_handle != 0) h_id = go->scene_handle;
            }
        }
        SceneIcallHelpers::write_handle(1u, argc, argv, out_res, h_id);
        return PROSCENIA_SCRIPT_OK;
    };
    auto beh_set_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const bool next = (argv[1].kind == PROSCENIA_VAL_BOOL) ? (argv[1].as.b != 0)
                                                                       : (argv[1].as.i32 != 0);
                if (n->enabled != next) {
                    n->enabled = next;
                    // Per Unity Behaviour.enabled docs, toggling enabled on a MonoBehaviour whose
                    // GameObject is activeInHierarchy invokes OnEnable / OnDisable synchronously.
                    if (n->class_id == 114 && !n->is_prefab_template && !n->destroyed &&
                        (!n->owner_go || is_go_hierarchy_active(n->owner_go))) {
                        if (next && !n->on_enable_called) {
                            if (!n->awake_called) {
                                n->awake_called = true;
                                invoke_behaviour_sync_phase(h, n, "Awake");
                            }
                            if (n->enabled && !n->destroyed &&
                                (!n->owner_go || is_go_hierarchy_active(n->owner_go))) {
                                n->on_enable_called = true;
                                invoke_behaviour_sync_phase(h, n, "OnEnable");
                            }
                        } else if (!next && n->on_enable_called) {
                            n->on_enable_called = false;
                            invoke_behaviour_sync_phase(h, n, "OnDisable");
                        }
                    } else if (n->class_id == 223 && n->owner_go && !n->is_prefab_template &&
                               !n->destroyed && is_go_hierarchy_active(n->owner_go)) {
                        self->notify_canvas_hierarchy_changed(h, n->owner_go);
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto beh_is_active_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool ok = false;
        if (self && h && argc >= 1) {
            void* cached = (argv[0].kind == PROSCENIA_VAL_PTR) ? argv[0].as.ptr : nullptr;
            if (!cached && argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj &&
                h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &cached);
            }
            if (const auto* n = self->find_native(cached)) {
                ok = n->enabled && (!n->owner_go || is_go_hierarchy_active(n->owner_go));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = ok ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_has_key = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool found = false;
        if (self && argc >= 1) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (!key.empty()) {
                found = self->prefs_int_.contains(key) || self->prefs_float_.contains(key) ||
                        self->prefs_str_.contains(key);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = found ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_set_int = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (!key.empty()) self->prefs_int_[key] = argv[1].as.i32;
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = 1; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_get_int = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        int32_t val = (argc >= 2) ? argv[1].as.i32 : 0;
        if (self && argc >= 1) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (auto it = self->prefs_int_.find(key); it != self->prefs_int_.end()) {
                val = it->second;
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = val; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_set_float = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (!key.empty()) self->prefs_float_[key] = argv[1].as.f32;
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = 1; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_get_float = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        float val = (argc >= 2) ? argv[1].as.f32 : 0.0f;
        if (self && argc >= 1) {
            std::string key;
            if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                key.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
            } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                if (span->begin && span->length > 0) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    for (int32_t i = 0; i < span->length; ++i) {
                        append_codepoint_utf8(key, static_cast<uint32_t>(u16[i]));
                    }
                }
            }
            if (auto it = self->prefs_float_.find(key); it != self->prefs_float_.end()) {
                val = it->second;
            }
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = val; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_set_string = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            const std::string key = uwr_read_span_or_str(argv[0]);
            const std::string val = uwr_read_span_or_str(argv[1]);
            if (!key.empty()) self->prefs_str_[key] = val;
        }
        if (out_res) { out_res->kind = PROSCENIA_VAL_BOOL; out_res->as.b = 1; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_get_string = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        std::string val = (argc >= 2) ? uwr_read_span_or_str(argv[1]) : std::string{};
        if (self && argc >= 1) {
            const std::string key = uwr_read_span_or_str(argv[0]);
            if (auto it = self->prefs_str_.find(key); it != self->prefs_str_.end()) {
                val = it->second;
            }
        }
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            // Unity 6000.x GetString_Injected(ref ManagedSpanWrapper key, ref ManagedSpanWrapper def, out ManagedSpanWrapper ret).
            static thread_local std::u16string s_prefs_ret_u16;
            s_prefs_ret_u16 = utf8_to_utf16_basic(val);
            ManagedSpanWrapper out_span{};
            out_span.begin = s_prefs_ret_u16.empty() ? nullptr : s_prefs_ret_u16.data();
            out_span.length = static_cast<int32_t>(s_prefs_ret_u16.size());
            std::memcpy(argv[2].as.ptr, &out_span, sizeof(out_span));
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res && h && h->vtable && h->vtable->create_string) {
            proscenia_vm_object_t sobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_string(h, proscenia_utf8_view_t{val.data(), val.size()}, &sobj,
                                         out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = sobj;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_delete_key = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 1) {
            const std::string key = uwr_read_span_or_str(argv[0]);
            if (!key.empty()) {
                self->prefs_int_.erase(key);
                self->prefs_float_.erase(key);
                self->prefs_str_.erase(key);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto prefs_delete_all = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self) {
            self->prefs_int_.clear();
            self->prefs_float_.clear();
            self->prefs_str_.clear();
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto obj_find_objects = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const proscenia_vm_object_t req_type = argv[0].as.obj;
        const bool include_inactive = (argc >= 2 && argv[1].as.i32 == 1);
        std::vector<proscenia_vm_object_t> matches;
        for (const auto& up : self->objects_) {
            const auto* nat = up.get();
            if (!nat || nat->is_prefab_template || nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            if (!include_inactive && nat->owner_go && !is_go_hierarchy_active(nat->owner_go)) {
                continue;
            }
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) != PROSCENIA_SCRIPT_OK ||
                obj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            if (h->vtable->is_instance_of_type) {
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, obj, req_type, &ok) != PROSCENIA_SCRIPT_OK ||
                    !ok) {
                    continue;
                }
            }
            matches.push_back(obj);
        }
        if (out_res && h->vtable->create_object_array_from_type) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array_from_type(h, req_type, matches.data(),
                                                         matches.size(), &arr,
                                                         out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto beh_get_enabled = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.b = (!n || n->enabled) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_set_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->layer = static_cast<uint32_t>(argv[1].as.i32);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_get_layer = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            const auto* n =
                (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
            out_res->as.i32 = n ? static_cast<int32_t>(n->layer) : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_set_tag = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
        auto* nat = self->find_native_mut(extract_native_ptr(h, argv[0]));
        if (!nat) return PROSCENIA_SCRIPT_OK;
        if (nat->class_id != 1 && nat->owner_go) nat = nat->owner_go;
        if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
            nat->tag_name.assign(argv[1].as.utf8.data, argv[1].as.utf8.length);
            nat->tag_name_utf16 = utf8_to_utf16_basic(nat->tag_name);
        } else if (argv[1].kind == PROSCENIA_VAL_OBJECT && argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL) {
            nat->tag_name = read_managed_string_utf8(h, argv[1].as.obj, 256u);
            nat->tag_name_utf16 = utf8_to_utf16_basic(nat->tag_name);
        } else if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
            if (span->begin && span->length > 0) {
                const auto* u16 = static_cast<const char16_t*>(span->begin);
                nat->tag_name_utf16.assign(u16, u16 + static_cast<size_t>(span->length));
                nat->tag_name = utf16_to_utf8_basic_str(nat->tag_name_utf16);
            } else {
                nat->tag_name.clear();
                nat->tag_name_utf16.clear();
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_get_tag_str = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        std::u16string tag = u"Untagged";
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                const NativeAssetObject* src =
                    (nat->class_id != 1 && nat->owner_go) ? nat->owner_go : nat;
                tag = src->tag_name_utf16;
            }
        }
        return return_managed_u16_str(h, tag, out_res, out_err);
    };
    auto go_get_tag = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR ||
            argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
        if (const auto* nat = self->find_native(argv[0].as.ptr)) {
            const NativeAssetObject* src =
                (nat->class_id != 1 && nat->owner_go) ? nat->owner_go : nat;
            span->begin = src->tag_name_utf16.data();
            span->length = static_cast<int32_t>(src->tag_name_utf16.size());
        } else {
            span->begin = nullptr;
            span->length = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto go_compare_tag = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        bool match = false;
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                const NativeAssetObject* src =
                    (nat->class_id != 1 && nat->owner_go) ? nat->owner_go : nat;
                if (argv[1].kind == PROSCENIA_VAL_UTF8_VIEW && argv[1].as.utf8.data) {
                    const std::string_view q(argv[1].as.utf8.data, argv[1].as.utf8.length);
                    match = (src->tag_name == q);
                } else if (argv[1].kind == PROSCENIA_VAL_OBJECT &&
                           argv[1].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                    const std::string q = read_managed_string_utf8(h, argv[1].as.obj, 256u);
                    match = (src->tag_name == q);
                } else if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                    const auto* span = static_cast<const ManagedSpanWrapper*>(argv[1].as.ptr);
                    if (span->begin && span->length >= 0) {
                        const auto* u16 = static_cast<const char16_t*>(span->begin);
                        const std::u16string_view q(u16, static_cast<size_t>(span->length));
                        match = (src->tag_name_utf16 == q);
                    }
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = match ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_w = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->screen_width_ : 1280;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_h = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->screen_height_ : 720;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto screen_dpi = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                         proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) { out_res->kind = PROSCENIA_VAL_F32; out_res->as.f32 = 96.0f; }
        return PROSCENIA_SCRIPT_OK;
    };
    auto physics2d_empty_hits = [](void*, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                                   proscenia_value_t* out_res,
                                   proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!h || !h->vtable || !h->vtable->load_assembly_file || !h->vtable->find_class ||
            !h->vtable->create_object_array || !out_res) {
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_vm_class_t s_hit2d_cls = PROSCENIA_VM_HANDLE_NULL;
        static proscenia_script_host_t* s_cached_host = nullptr;
        if (s_cached_host != h) {
            s_cached_host = h;
            s_hit2d_cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_assembly_t mod = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->load_assembly_file(h, "UnityEngine.Physics2DModule", &mod, out_err) ==
                    PROSCENIA_SCRIPT_OK &&
                mod != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->find_class(h, mod, "UnityEngine", "RaycastHit2D", &s_hit2d_cls);
            }
        }
        if (s_hit2d_cls != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, s_hit2d_cls, nullptr, 0u, &arr, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_mem_mb = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 16384;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_vram_mb = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                              proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 4096;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto sysinfo_max_gfx_buf = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                  proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = 268435456LL;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto quat_to_euler_rad = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Unity public docs: Euler angles use intrinsic ZXY rotation order (R = Ry * Rx * Rz).
        Quat q{};
        if (argc >= 1) {
            if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(&q, argv[0].as.ptr, sizeof(Quat));
            } else if (argv[0].kind == PROSCENIA_VAL_QUAT || argv[0].kind == PROSCENIA_VAL_VEC4) {
                q = Quat{argv[0].as.v4.x, argv[0].as.v4.y, argv[0].as.v4.z, argv[0].as.v4.w};
            }
        }
        const float len_sq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        if (len_sq > 1e-12f) {
            const float inv = 1.0f / std::sqrt(len_sq);
            q.x *= inv;
            q.y *= inv;
            q.z *= inv;
            q.w *= inv;
        } else {
            q = Quat{0.0f, 0.0f, 0.0f, 1.0f};
        }
        const float r00 = 1.0f - 2.0f * (q.y * q.y + q.z * q.z);
        const float r02 = 2.0f * (q.x * q.z + q.w * q.y);
        const float r10 = 2.0f * (q.x * q.y + q.w * q.z);
        const float r11 = 1.0f - 2.0f * (q.x * q.x + q.z * q.z);
        const float r12 = 2.0f * (q.y * q.z - q.w * q.x);
        const float r20 = 2.0f * (q.x * q.z - q.w * q.y);
        const float r22 = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
        const float sin_x = std::clamp(-r12, -1.0f, 1.0f);
        const float ex = std::asin(sin_x);
        float ey = 0.0f;
        float ez = 0.0f;
        if (std::fabs(sin_x) < 0.999999f) {
            ey = std::atan2(r02, r22);
            ez = std::atan2(r10, r11);
        } else {
            ey = std::atan2(-r20, r00);
            ez = 0.0f;
        }
        const Vec3 euler{ex, ey, ez};
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &euler, sizeof(Vec3));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_VEC3;
            out_res->as.v3 = {euler.x, euler.y, euler.z};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto quat_from_euler_rad = [](void*, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        Vec3 e = Vec3::zero();
        if (argc >= 1) {
            if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(&e, argv[0].as.ptr, sizeof(Vec3));
            } else if (argv[0].kind == PROSCENIA_VAL_VEC3) {
                e = Vec3{argv[0].as.v3.x, argv[0].as.v3.y, argv[0].as.v3.z};
            }
        }
        const float cx = std::cos(e.x * 0.5f);
        const float sx = std::sin(e.x * 0.5f);
        const float cy = std::cos(e.y * 0.5f);
        const float sy = std::sin(e.y * 0.5f);
        const float cz = std::cos(e.z * 0.5f);
        const float sz = std::sin(e.z * 0.5f);
        const Quat q{
            cy * sx * cz + sy * cx * sz,
            sy * cx * cz - cy * sx * sz,
            cy * cx * sz - sy * sx * cz,
            cy * cx * cz + sy * sx * sz,
        };
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memcpy(argv[1].as.ptr, &q, sizeof(Quat));
        } else if (out_res) {
            out_res->kind = PROSCENIA_VAL_QUAT;
            out_res->as.v4 = {q.x, q.y, q.z, q.w};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct QuatOps {
        static Quat read_quat(const proscenia_value_t& v) noexcept {
            Quat q{0.0f, 0.0f, 0.0f, 1.0f};
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                std::memcpy(&q, v.as.ptr, sizeof(Quat));
            } else if (v.kind == PROSCENIA_VAL_QUAT || v.kind == PROSCENIA_VAL_VEC4) {
                q = Quat{v.as.v4.x, v.as.v4.y, v.as.v4.z, v.as.v4.w};
            }
            return q;
        }
        static Vec3 read_vec3(const proscenia_value_t& v) noexcept {
            Vec3 r = Vec3::zero();
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                std::memcpy(&r, v.as.ptr, sizeof(Vec3));
            } else if (v.kind == PROSCENIA_VAL_VEC3) {
                r = Vec3{v.as.v3.x, v.as.v3.y, v.as.v3.z};
            }
            return r;
        }
        static Quat norm(Quat q) noexcept {
            const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
            if (n2 > 1e-12f) {
                const float inv = 1.0f / std::sqrt(n2);
                return Quat{q.x * inv, q.y * inv, q.z * inv, q.w * inv};
            }
            return Quat{0.0f, 0.0f, 0.0f, 1.0f};
        }
        static void write_out(uint32_t argc, const proscenia_value_t* argv, uint32_t out_idx,
                              proscenia_value_t* out_res, const Quat& q) noexcept {
            if (argc > out_idx && argv[out_idx].kind == PROSCENIA_VAL_PTR && argv[out_idx].as.ptr) {
                std::memcpy(argv[out_idx].as.ptr, &q, sizeof(Quat));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_QUAT;
                out_res->as.v4 = {q.x, q.y, q.z, q.w};
            }
        }
        static proscenia_script_status_t lerp_impl(uint32_t argc, const proscenia_value_t* argv,
                                                   proscenia_value_t* out_res,
                                                   bool clamped) noexcept {
            if (argc < 3) return PROSCENIA_SCRIPT_OK;
            Quat a = norm(read_quat(argv[0]));
            Quat b = norm(read_quat(argv[1]));
            float t = (argv[2].kind == PROSCENIA_VAL_F32) ? argv[2].as.f32
                                                          : static_cast<float>(argv[2].as.f64);
            if (clamped) t = std::clamp(t, 0.0f, 1.0f);
            const float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
            if (dot < 0.0f) {
                b.x = -b.x;
                b.y = -b.y;
                b.z = -b.z;
                b.w = -b.w;
            }
            const float om = 1.0f - t;
            const Quat r = norm(Quat{a.x * om + b.x * t, a.y * om + b.y * t, a.z * om + b.z * t,
                                     a.w * om + b.w * t});
            write_out(argc, argv, 3u, out_res, r);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t lerp(void*, proscenia_script_host_t*, uint32_t argc,
                                              const proscenia_value_t* argv,
                                              proscenia_value_t* out_res, proscenia_error_buf_t*) {
            return lerp_impl(argc, argv, out_res, true);
        }
        static proscenia_script_status_t lerp_unclamped(void*, proscenia_script_host_t*,
                                                        uint32_t argc,
                                                        const proscenia_value_t* argv,
                                                        proscenia_value_t* out_res,
                                                        proscenia_error_buf_t*) {
            return lerp_impl(argc, argv, out_res, false);
        }
        static proscenia_script_status_t slerp_impl(uint32_t argc, const proscenia_value_t* argv,
                                                    proscenia_value_t* out_res,
                                                    bool clamped) noexcept {
            if (argc < 3) return PROSCENIA_SCRIPT_OK;
            Quat a = norm(read_quat(argv[0]));
            Quat b = norm(read_quat(argv[1]));
            float t = (argv[2].kind == PROSCENIA_VAL_F32) ? argv[2].as.f32
                                                          : static_cast<float>(argv[2].as.f64);
            if (clamped) t = std::clamp(t, 0.0f, 1.0f);
            float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
            if (dot < 0.0f) {
                dot = -dot;
                b.x = -b.x;
                b.y = -b.y;
                b.z = -b.z;
                b.w = -b.w;
            }
            Quat r{};
            if (dot > 0.9995f) {
                const float om = 1.0f - t;
                r = norm(Quat{a.x * om + b.x * t, a.y * om + b.y * t, a.z * om + b.z * t,
                              a.w * om + b.w * t});
            } else {
                const float theta = std::acos(std::clamp(dot, -1.0f, 1.0f));
                const float sin_theta = std::sin(theta);
                const float w0 = std::sin((1.0f - t) * theta) / sin_theta;
                const float w1 = std::sin(t * theta) / sin_theta;
                r = norm(Quat{a.x * w0 + b.x * w1, a.y * w0 + b.y * w1, a.z * w0 + b.z * w1,
                              a.w * w0 + b.w * w1});
            }
            write_out(argc, argv, 3u, out_res, r);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t slerp(void*, proscenia_script_host_t*, uint32_t argc,
                                               const proscenia_value_t* argv,
                                               proscenia_value_t* out_res, proscenia_error_buf_t*) {
            return slerp_impl(argc, argv, out_res, true);
        }
        static proscenia_script_status_t slerp_unclamped(void*, proscenia_script_host_t*,
                                                         uint32_t argc,
                                                         const proscenia_value_t* argv,
                                                         proscenia_value_t* out_res,
                                                         proscenia_error_buf_t*) {
            return slerp_impl(argc, argv, out_res, false);
        }
        static proscenia_script_status_t angle_axis(void*, proscenia_script_host_t*, uint32_t argc,
                                                    const proscenia_value_t* argv,
                                                    proscenia_value_t* out_res,
                                                    proscenia_error_buf_t*) {
            if (argc < 2) return PROSCENIA_SCRIPT_OK;
            const float deg = (argv[0].kind == PROSCENIA_VAL_F32)
                                  ? argv[0].as.f32
                                  : static_cast<float>(argv[0].as.f64);
            Vec3 axis = read_vec3(argv[1]);
            const float n2 = axis.x * axis.x + axis.y * axis.y + axis.z * axis.z;
            Quat q{0.0f, 0.0f, 0.0f, 1.0f};
            if (n2 > 1e-12f) {
                const float inv = 1.0f / std::sqrt(n2);
                const float half = deg * (3.14159265358979323846f / 360.0f);
                const float s = std::sin(half);
                q = Quat{axis.x * inv * s, axis.y * inv * s, axis.z * inv * s, std::cos(half)};
            }
            write_out(argc, argv, 2u, out_res, q);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t look_rotation(void*, proscenia_script_host_t*,
                                                       uint32_t argc, const proscenia_value_t* argv,
                                                       proscenia_value_t* out_res,
                                                       proscenia_error_buf_t*) {
            if (argc < 1) return PROSCENIA_SCRIPT_OK;
            Vec3 fwd = read_vec3(argv[0]);
            Vec3 up = (argc >= 2) ? read_vec3(argv[1]) : Vec3{0.0f, 1.0f, 0.0f};
            const float fn = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z);
            Quat q{0.0f, 0.0f, 0.0f, 1.0f};
            if (fn > 1e-6f) {
                Vec3 z{fwd.x / fn, fwd.y / fn, fwd.z / fn};
                Vec3 x{up.y * z.z - up.z * z.y, up.z * z.x - up.x * z.z, up.x * z.y - up.y * z.x};
                float xn = std::sqrt(x.x * x.x + x.y * x.y + x.z * x.z);
                if (xn <= 1e-6f) {
                    up = (std::fabs(z.y) < 0.99f) ? Vec3{0.0f, 1.0f, 0.0f} : Vec3{1.0f, 0.0f, 0.0f};
                    x = Vec3{up.y * z.z - up.z * z.y, up.z * z.x - up.x * z.z,
                             up.x * z.y - up.y * z.x};
                    xn = std::sqrt(x.x * x.x + x.y * x.y + x.z * x.z);
                }
                if (xn > 1e-6f) {
                    x.x /= xn;
                    x.y /= xn;
                    x.z /= xn;
                    const Vec3 y{z.y * x.z - z.z * x.y, z.z * x.x - z.x * x.z,
                                 z.x * x.y - z.y * x.x};
                    const float m00 = x.x, m01 = y.x, m02 = z.x;
                    const float m10 = x.y, m11 = y.y, m12 = z.y;
                    const float m20 = x.z, m21 = y.z, m22 = z.z;
                    const float tr = m00 + m11 + m22;
                    if (tr > 0.0f) {
                        const float s = std::sqrt(tr + 1.0f) * 2.0f;
                        q = Quat{(m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s, 0.25f * s};
                    } else if (m00 > m11 && m00 > m22) {
                        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
                        q = Quat{0.25f * s, (m01 + m10) / s, (m02 + m20) / s, (m21 - m12) / s};
                    } else if (m11 > m22) {
                        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
                        q = Quat{(m01 + m10) / s, 0.25f * s, (m12 + m21) / s, (m02 - m20) / s};
                    } else {
                        const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
                        q = Quat{(m02 + m20) / s, (m12 + m21) / s, 0.25f * s, (m10 - m01) / s};
                    }
                    q = norm(q);
                }
            }
            write_out(argc, argv, 2u, out_res, q);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t from_to(void*, proscenia_script_host_t*, uint32_t argc,
                                                 const proscenia_value_t* argv,
                                                 proscenia_value_t* out_res,
                                                 proscenia_error_buf_t*) {
            if (argc < 2) return PROSCENIA_SCRIPT_OK;
            Vec3 a = read_vec3(argv[0]);
            Vec3 b = read_vec3(argv[1]);
            const float na = std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z);
            const float nb = std::sqrt(b.x * b.x + b.y * b.y + b.z * b.z);
            Quat q{0.0f, 0.0f, 0.0f, 1.0f};
            if (na > 1e-6f && nb > 1e-6f) {
                a.x /= na; a.y /= na; a.z /= na;
                b.x /= nb; b.y /= nb; b.z /= nb;
                const float dot = std::clamp(a.x * b.x + a.y * b.y + a.z * b.z, -1.0f, 1.0f);
                if (dot < -0.999999f) {
                    Vec3 ortho = (std::fabs(a.x) < 0.9f) ? Vec3{1.0f, 0.0f, 0.0f}
                                                         : Vec3{0.0f, 1.0f, 0.0f};
                    Vec3 axis{a.y * ortho.z - a.z * ortho.y, a.z * ortho.x - a.x * ortho.z,
                              a.x * ortho.y - a.y * ortho.x};
                    const float an = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
                    if (an > 1e-6f) q = Quat{axis.x / an, axis.y / an, axis.z / an, 0.0f};
                } else {
                    const Vec3 c{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z,
                                 a.x * b.y - a.y * b.x};
                    q = norm(Quat{c.x, c.y, c.z, 1.0f + dot});
                }
            }
            write_out(argc, argv, 2u, out_res, q);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t to_axis_angle_rad(void*, proscenia_script_host_t*,
                                                           uint32_t argc,
                                                           const proscenia_value_t* argv,
                                                           proscenia_value_t*,
                                                           proscenia_error_buf_t*) {
            if (argc < 3) return PROSCENIA_SCRIPT_OK;
            Quat q = norm(read_quat(argv[0]));
            if (q.w < 0.0f) {
                q.x = -q.x; q.y = -q.y; q.z = -q.z; q.w = -q.w;
            }
            const float angle = 2.0f * std::acos(std::clamp(q.w, -1.0f, 1.0f));
            const float s = std::sqrt(std::max(0.0f, 1.0f - q.w * q.w));
            const Vec3 axis = (s > 1e-6f) ? Vec3{q.x / s, q.y / s, q.z / s} : Vec3{1.0f, 0.0f, 0.0f};
            if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                std::memcpy(argv[1].as.ptr, &axis, sizeof(Vec3));
            }
            if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                std::memcpy(argv[2].as.ptr, &angle, sizeof(float));
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t inverse(void*, proscenia_script_host_t*, uint32_t argc,
                                                 const proscenia_value_t* argv,
                                                 proscenia_value_t* out_res,
                                                 proscenia_error_buf_t*) {
            if (argc < 1) return PROSCENIA_SCRIPT_OK;
            const Quat q = read_quat(argv[0]);
            const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
            const float inv = (n2 > 1e-12f) ? (1.0f / n2) : 1.0f;
            const Quat r{-q.x * inv, -q.y * inv, -q.z * inv, q.w * inv};
            write_out(argc, argv, 1u, out_res, r);
            return PROSCENIA_SCRIPT_OK;
        }
    };
    auto go_get_components_internal = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                                         proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 7) return PROSCENIA_SCRIPT_OK;
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        const proscenia_vm_object_t type_obj =
            (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
        const bool recursive = (argv[3].kind == PROSCENIA_VAL_BOOL) ? (argv[3].as.b != 0)
                                                                      : (argv[3].as.i32 != 0);
        const bool include_inactive = (argv[4].kind == PROSCENIA_VAL_BOOL)
                                          ? (argv[4].as.b != 0)
                                          : (argv[4].as.i32 != 0);
        const bool reverse = (argv[5].kind == PROSCENIA_VAL_BOOL)
                                 ? (argv[5].as.b != 0)
                                 : (argv[5].as.i32 != 0);
        const proscenia_vm_object_t result_list =
            (argv[6].kind == PROSCENIA_VAL_OBJECT) ? argv[6].as.obj : PROSCENIA_VM_HANDLE_NULL;

        auto is_active_in_hierarchy = [](const NativeAssetObject* cur_go) -> bool {
            const NativeAssetObject* cur = cur_go;
            for (int depth = 0; cur && depth < 64; ++depth) {
                if (!cur->active_self) return false;
                if (!cur->transform || !cur->transform->parent) break;
                cur = cur->transform->parent->owner_go;
            }
            return true;
        };

        std::vector<proscenia_vm_object_t> matches;
        auto append_go_comps = [&](const NativeAssetObject* cur_go) {
            if (!cur_go) return;
            for (const auto* comp : cur_go->components) {
                if (!comp || comp->destroyed || comp->gc_handle == PROSCENIA_VM_HANDLE_NULL ||
                    !h->vtable->resolve_handle) {
                    continue;
                }
                proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, comp->gc_handle, &cobj) != PROSCENIA_SCRIPT_OK ||
                    cobj == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                int32_t ok = 1;
                if (type_obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                    ok = 0;
                    (void)h->vtable->is_instance_of_type(h, cobj, type_obj, &ok);
                }
                if (ok) matches.push_back(cobj);
            }
        };
        if (reverse) {
            // Public Unity GetComponentsInParent maps to GetComponentsInternal(..., reverse=true).
            const NativeAssetObject* cur_go = go;
            for (int depth = 0; cur_go && depth < 64; ++depth) {
                if (include_inactive || is_active_in_hierarchy(cur_go)) {
                    append_go_comps(cur_go);
                }
                if (!recursive || !cur_go->transform || !cur_go->transform->parent) break;
                cur_go = cur_go->transform->parent->owner_go;
            }
        } else {
            auto collect_go = [&](auto&& self_fn, const NativeAssetObject* cur_go, int depth) -> void {
                if (!cur_go || depth > 32) return;
                if (!include_inactive && !cur_go->active_self) return;
                append_go_comps(cur_go);
                if (recursive && cur_go->transform) {
                    for (const auto* ch_tr : cur_go->transform->children) {
                        if (ch_tr && ch_tr->owner_go) {
                            self_fn(self_fn, ch_tr->owner_go, depth + 1);
                        }
                    }
                }
            };
            if (!recursive || include_inactive || is_active_in_hierarchy(go)) {
                collect_go(collect_go, go, 0);
            }
        }

        if (result_list != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_object_class &&
            h->vtable->find_method && h->vtable->invoke_method) {
            proscenia_vm_class_t lcls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, result_list, &lcls) == PROSCENIA_SCRIPT_OK) {
                proscenia_vm_method_t m_clear = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->find_method(h, lcls, "Clear", 0u, &m_clear) == PROSCENIA_SCRIPT_OK &&
                    m_clear != PROSCENIA_VM_HANDLE_NULL) {
                    (void)h->vtable->invoke_method(h, m_clear, result_list, 0u, nullptr, nullptr,
                                                   nullptr);
                }
                proscenia_vm_method_t m_add = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->find_method(h, lcls, "Add", 1u, &m_add) == PROSCENIA_SCRIPT_OK &&
                    m_add != PROSCENIA_VM_HANDLE_NULL) {
                    for (auto cobj : matches) {
                        proscenia_value_t av{};
                        av.kind = PROSCENIA_VAL_OBJECT;
                        av.as.obj = cobj;
                        (void)h->vtable->invoke_method(h, m_add, result_list, 1u, &av, nullptr,
                                                       nullptr);
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res && type_obj != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->create_object_array_from_type) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array_from_type(h, type_obj, matches.data(),
                                                         matches.size(), &arr,
                                                         out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
                return PROSCENIA_SCRIPT_OK;
            }
        }
        if (out_res && h->vtable->create_object_array) {
            proscenia_vm_class_t elem_cls =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Component");
            if (!matches.empty() && h->vtable->get_object_class) {
                proscenia_vm_class_t actual = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->get_object_class(h, matches[0], &actual) == PROSCENIA_SCRIPT_OK &&
                    actual != PROSCENIA_VM_HANDLE_NULL) {
                    elem_cls = actual;
                }
            }
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, elem_cls, matches.data(), matches.size(), &arr,
                                               out_err) == PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto comp_get_components_list = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t*,
                                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 3 ||
            argv[2].kind != PROSCENIA_VAL_OBJECT || argv[2].as.obj == PROSCENIA_VM_HANDLE_NULL ||
            !h->vtable->get_object_class || !h->vtable->find_method ||
            !h->vtable->invoke_method) {
            return PROSCENIA_SCRIPT_OK;
        }
        const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        const proscenia_vm_object_t list_obj = argv[2].as.obj;
        proscenia_vm_class_t list_cls = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->get_object_class(h, list_obj, &list_cls) != PROSCENIA_SCRIPT_OK) {
            return PROSCENIA_SCRIPT_OK;
        }
        proscenia_vm_method_t m_clear = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->find_method(h, list_cls, "Clear", 0u, &m_clear) == PROSCENIA_SCRIPT_OK &&
            m_clear != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->invoke_method(h, m_clear, list_obj, 0u, nullptr, nullptr, nullptr);
        }
        if (!go) return PROSCENIA_SCRIPT_OK;
        const proscenia_vm_object_t search_type =
            (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_add = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->find_method(h, list_cls, "Add", 1u, &m_add) != PROSCENIA_SCRIPT_OK ||
            m_add == PROSCENIA_VM_HANDLE_NULL || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        for (const auto* c : go->components) {
            if (!c || c->destroyed || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
            proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, c->gc_handle, &cobj) != PROSCENIA_SCRIPT_OK ||
                cobj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            if (search_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, cobj, search_type, &ok) != PROSCENIA_SCRIPT_OK ||
                    !ok) {
                    continue;
                }
            }
            proscenia_value_t arg{};
            arg.kind = PROSCENIA_VAL_OBJECT;
            arg.as.obj = cobj;
            (void)h->vtable->invoke_method(h, m_add, list_obj, 1u, &arg, nullptr, nullptr);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct GoHierarchyLookup {
        static proscenia_script_status_t run(void* ud, proscenia_script_host_t* h, uint32_t argc,
                                             const proscenia_value_t* argv,
                                             proscenia_value_t* out_res, int mode,
                                             bool return_obj = false) {
            if (out_res) {
                if (return_obj) {
                    out_res->kind = PROSCENIA_VAL_OBJECT;
                    out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
                } else {
                    out_res->kind = PROSCENIA_VAL_PTR;
                    out_res->as.ptr = nullptr;
                }
            }
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || !h || argc < 2 || !h->vtable->resolve_handle ||
                (!return_obj && !h->vtable->get_gc_handle_intptr)) {
                return PROSCENIA_SCRIPT_OK;
            }
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            const auto* start_go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
            if (!start_go) return PROSCENIA_SCRIPT_OK;
            const proscenia_vm_object_t req_type =
                (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
            const bool include_inactive =
                (mode == 0)
                    ? true
                    : (argc >= 3 &&
                       ((argv[2].kind == PROSCENIA_VAL_BOOL && argv[2].as.b != 0) ||
                        (argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 != 0)));

            auto match_comp = [&](const NativeAssetObject* c) -> bool {
                if (!c || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) return false;
                proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, c->gc_handle, &cobj) != PROSCENIA_SCRIPT_OK ||
                    cobj == PROSCENIA_VM_HANDLE_NULL) {
                    return false;
                }
                if (req_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                    int32_t ok = 0;
                    if (h->vtable->is_instance_of_type(h, cobj, req_type, &ok) !=
                            PROSCENIA_SCRIPT_OK ||
                        !ok) {
                        return false;
                    }
                }
                return true;
            };

            auto match_go = [&](const NativeAssetObject* go) -> const NativeAssetObject* {
                if (!go) return nullptr;
                if (!include_inactive && !go->active_self) return nullptr;
                for (const auto* c : go->components) {
                    if (match_comp(c)) return c;
                }
                if (go->transform && match_comp(go->transform)) return go->transform;
                return nullptr;
            };

            const NativeAssetObject* hit = nullptr;
            if (mode == 0) {
                hit = match_go(start_go);
            } else if (mode == 1) { // parent chain
                const NativeAssetObject* cur_tr = start_go->transform;
                for (int depth = 0; depth < 64 && !hit; ++depth) {
                    const NativeAssetObject* cur_go =
                        (depth == 0) ? start_go : (cur_tr ? cur_tr->owner_go : nullptr);
                    if (cur_go) hit = match_go(cur_go);
                    if (!cur_tr || !cur_tr->parent) break;
                    cur_tr = cur_tr->parent;
                }
            } else { // children DFS
                auto dfs = [&](auto&& fn, const NativeAssetObject* go, int depth) -> void {
                    if (!go || depth > 32 || hit) return;
                    hit = match_go(go);
                    if (hit || !go->transform) return;
                    for (const auto* ch_tr : go->transform->children) {
                        if (ch_tr && ch_tr->owner_go) {
                            fn(fn, ch_tr->owner_go, depth + 1);
                            if (hit) return;
                        }
                    }
                };
                dfs(dfs, start_go, 0);
            }

            if (hit && out_res) {
                if (return_obj) {
                    proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, hit->gc_handle, &resolved) ==
                        PROSCENIA_SCRIPT_OK) {
                        out_res->as.obj = resolved;
                    }
                } else {
                    void* gc_ptr = nullptr;
                    if (h->vtable->get_gc_handle_intptr(h, hit->gc_handle, &gc_ptr) ==
                        PROSCENIA_SCRIPT_OK) {
                        out_res->as.ptr = gc_ptr;
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    auto go_get_comp_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 0, false);
    };
    auto go_get_comp_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 0, true);
    };
    auto go_get_comp_parent_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 1, false);
    };
    auto go_get_comp_parent_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 1, true);
    };
    auto go_get_comp_child_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 2, false);
    };
    auto go_get_comp_child_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 2, true);
    };
    struct CompByNameLookup {
        static proscenia_script_status_t run(void* ud, proscenia_script_host_t* h, uint32_t argc,
                                             const proscenia_value_t* argv,
                                             proscenia_value_t* out_res, bool return_obj) {
            if (out_res) {
                if (return_obj) {
                    out_res->kind = PROSCENIA_VAL_OBJECT;
                    out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
                } else {
                    out_res->kind = PROSCENIA_VAL_PTR;
                    out_res->as.ptr = nullptr;
                }
            }
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || !h || argc < 2 ||
                (return_obj ? !h->vtable->resolve_handle : !h->vtable->get_gc_handle_intptr)) {
                return PROSCENIA_SCRIPT_OK;
            }
            if (argv[1].kind == PROSCENIA_VAL_OBJECT) {
                return GoHierarchyLookup::run(ud, h, argc, argv, out_res, 0, return_obj);
            }
            const auto* nat = self->find_native(extract_native_ptr(h, argv[0]));
            const NativeAssetObject* go =
                nat ? ((nat->class_id == 1) ? nat : nat->owner_go) : nullptr;
            if (!go) return PROSCENIA_SCRIPT_OK;
            const std::string want = uwr_read_span_or_str(argv[1]);
            if (want.empty()) return PROSCENIA_SCRIPT_OK;
            auto matches = [&](const NativeAssetObject* c) -> bool {
                if (!c || c->destroyed || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) return false;
                if (!c->script_full_name.empty()) {
                    if (c->script_full_name == want) return true;
                    const auto dot = c->script_full_name.rfind('.');
                    if (dot != std::string::npos && c->script_full_name.substr(dot + 1u) == want) {
                        return true;
                    }
                }
                if (!c->name_utf8.empty() && c->name_utf8 == want) return true;
                return false;
            };
            const NativeAssetObject* hit = nullptr;
            if (go->transform && matches(go->transform)) hit = go->transform;
            if (!hit) {
                for (const auto* c : go->components) {
                    if (matches(c)) {
                        hit = c;
                        break;
                    }
                }
            }
            if (hit && out_res) {
                if (return_obj) {
                    proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, hit->gc_handle, &resolved) ==
                        PROSCENIA_SCRIPT_OK) {
                        out_res->as.obj = resolved;
                    }
                } else {
                    void* gc_ptr = nullptr;
                    if (h->vtable->get_gc_handle_intptr(h, hit->gc_handle, &gc_ptr) ==
                        PROSCENIA_SCRIPT_OK) {
                        out_res->as.ptr = gc_ptr;
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    auto comp_get_comp_by_name_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        return CompByNameLookup::run(ud, h, argc, argv, out_res, false);
    };
    auto comp_get_comp_by_name_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        return CompByNameLookup::run(ud, h, argc, argv, out_res, true);
    };
    auto go_get_comp_fast_path = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t*,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc < 3 || argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        // Public Unity FastPath convention: argv[2] points one reference-slot past the result.
        auto* result_slot = reinterpret_cast<proscenia_vm_object_t*>(argv[2].as.ptr) - 1;
        *result_slot = PROSCENIA_VM_HANDLE_NULL;
        if (!self || !h || !h->vtable->resolve_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        void* native_ptr = nullptr;
        if (argv[0].kind == PROSCENIA_VAL_PTR) {
            native_ptr = argv[0].as.ptr;
        } else if (argv[0].kind == PROSCENIA_VAL_OBJECT && argv[0].as.obj != PROSCENIA_VM_HANDLE_NULL &&
                   h->vtable->get_field_ptr) {
            (void)h->vtable->get_field_ptr(h, argv[0].as.obj, "m_CachedPtr", &native_ptr);
        }
        const auto* nat = self->find_native(native_ptr);
        const auto* go = nat ? (nat->class_id == 1 ? nat : nat->owner_go) : nullptr;
        if (!go) return PROSCENIA_SCRIPT_OK;
        const proscenia_vm_object_t req_type =
            (argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj : PROSCENIA_VM_HANDLE_NULL;
        for (const auto* c : go->components) {
            if (!c || c->destroyed || c->gc_handle == PROSCENIA_VM_HANDLE_NULL) continue;
            proscenia_vm_object_t cobj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, c->gc_handle, &cobj) != PROSCENIA_SCRIPT_OK ||
                cobj == PROSCENIA_VM_HANDLE_NULL) {
                continue;
            }
            if (req_type != PROSCENIA_VM_HANDLE_NULL && h->vtable->is_instance_of_type) {
                int32_t ok = 0;
                if (h->vtable->is_instance_of_type(h, cobj, req_type, &ok) != PROSCENIA_SCRIPT_OK ||
                    !ok) {
                    continue;
                }
            }
            *result_slot = cobj;
            return PROSCENIA_SCRIPT_OK;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_anchor_min = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->anchor_min : Vec2{0.5f, 0.5f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_anchor_min = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const Vec2 before = RectTransformHelper::calc_size(self, n, 0);
                n->anchor_min = *static_cast<const Vec2*>(argv[1].as.ptr);
                const Vec2 after = RectTransformHelper::calc_size(self, n, 0);
                if (n->owner_go && (std::fabs(after.x - before.x) > 1e-4f ||
                                    std::fabs(after.y - before.y) > 1e-4f)) {
                    self->notify_rect_transform_dimensions_changed(h, n->owner_go);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_anchor_max = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->anchor_max : Vec2{0.5f, 0.5f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_anchor_max = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const Vec2 before = RectTransformHelper::calc_size(self, n, 0);
                n->anchor_max = *static_cast<const Vec2*>(argv[1].as.ptr);
                const Vec2 after = RectTransformHelper::calc_size(self, n, 0);
                if (n->owner_go && (std::fabs(after.x - before.x) > 1e-4f ||
                                    std::fabs(after.y - before.y) > 1e-4f)) {
                    self->notify_rect_transform_dimensions_changed(h, n->owner_go);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_anchored_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->anchored_position : Vec2{0.0f, 0.0f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_anchored_pos = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->anchored_position = *static_cast<const Vec2*>(argv[1].as.ptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_size_delta = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->size_delta : Vec2{100.0f, 100.0f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_size_delta = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                const Vec2 before = RectTransformHelper::calc_size(self, n, 0);
                n->size_delta = *static_cast<const Vec2*>(argv[1].as.ptr);
                const Vec2 after = RectTransformHelper::calc_size(self, n, 0);
                if (n->owner_go && (std::fabs(after.x - before.x) > 1e-4f ||
                                    std::fabs(after.y - before.y) > 1e-4f)) {
                    self->notify_rect_transform_dimensions_changed(h, n->owner_go);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_pivot = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            *static_cast<Vec2*>(argv[1].as.ptr) = n ? n->pivot : Vec2{0.5f, 0.5f};
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_set_pivot = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                n->pivot = *static_cast<const Vec2*>(argv[1].as.ptr);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto rt_get_rect = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
            if (n) {
                const Vec2 sz = RectTransformHelper::calc_size(self, n, 0);
                *static_cast<Rect*>(argv[1].as.ptr) =
                    Rect{-sz.x * n->pivot.x, -sz.y * n->pivot.y, sz.x, sz.y};
            } else {
                *static_cast<Rect*>(argv[1].as.ptr) = Rect{0.0f, 0.0f, 0.0f, 0.0f};
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_quit = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                       const proscenia_value_t* argv, proscenia_value_t*,
                       proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t exit_code = 0;
        if (argc >= 1 && (argv[0].kind == PROSCENIA_VAL_I32 || argv[0].kind == PROSCENIA_VAL_U32)) {
            exit_code = argv[0].as.i32;
        }
        if (auto* self = static_cast<UnityObjectBridge*>(ud)) {
            self->request_quit(exit_code);
        }
        log_message(LogLevel::Info,
                    "Application.Quit requested (exitCode=" + std::to_string(exit_code) + ")");
        return PROSCENIA_SCRIPT_OK;
    };
    auto app_get_target_fps = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 60;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto display_get_w = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->screen_width_ : 1280;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto display_get_h = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                            proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = self ? self->screen_height_ : 720;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto display_get_ext = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t*,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 3 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr &&
            argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            *static_cast<int32_t*>(argv[1].as.ptr) = self ? self->screen_width_ : 1280;
            *static_cast<int32_t*>(argv[2].as.ptr) = self ? self->screen_height_ : 720;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto display_relative_mouse_at = [](void*, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        // UnityEngine.Display::RelativeMouseAtImpl(int x, int y, out int rx, out int ry) -> int displayIndex
        const int32_t x = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32 : 0;
        const int32_t y = (argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            *static_cast<int32_t*>(argv[2].as.ptr) = x;
        }
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            *static_cast<int32_t*>(argv[3].as.ptr) = y;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct CpuComputeBuffer {
        int32_t count = 0;
        int32_t stride = 0;
        std::vector<uint8_t> bytes;
        static uintptr_t ptr_arg(const proscenia_value_t& v) {
            if (v.kind == PROSCENIA_VAL_PTR) return reinterpret_cast<uintptr_t>(v.as.ptr);
            if (v.kind == PROSCENIA_VAL_I64) return static_cast<uintptr_t>(v.as.i64);
            return 0u;
        }
    };
    static auto* s_compute_buffers = new std::unordered_map<uintptr_t, std::unique_ptr<CpuComputeBuffer>>();
    auto cb_init = [](void*, proscenia_script_host_t*, uint32_t argc,
                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        const int32_t count = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32 : 0;
        const int32_t stride = (argc >= 2 && argv[1].kind == PROSCENIA_VAL_I32) ? argv[1].as.i32 : 0;
        void* ptr = nullptr;
        if (count > 0 && stride > 0) {
            const uint64_t total = static_cast<uint64_t>(count) * static_cast<uint64_t>(stride);
            constexpr uint64_t kMaxComputeBufferBytes = 64ULL * 1024ULL * 1024ULL;
            if (total <= kMaxComputeBufferBytes) {
                auto rec = std::make_unique<CpuComputeBuffer>();
                rec->count = count;
                rec->stride = stride;
                rec->bytes.resize(static_cast<size_t>(total), 0u);
                ptr = rec.get();
                s_compute_buffers->emplace(reinterpret_cast<uintptr_t>(ptr), std::move(rec));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = ptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cb_destroy = [](void*, proscenia_script_host_t*, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 1) {
            const uintptr_t key = CpuComputeBuffer::ptr_arg(argv[0]);
            if (key != 0u) s_compute_buffers->erase(key);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cb_is_valid = [](void*, proscenia_script_host_t*, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        const bool valid = (argc >= 1) &&
                           s_compute_buffers->find(CpuComputeBuffer::ptr_arg(argv[0])) !=
                               s_compute_buffers->end();
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = valid ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cb_get_count = [](void*, proscenia_script_host_t*, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t val = 0;
        if (argc >= 1) {
            if (auto it = s_compute_buffers->find(CpuComputeBuffer::ptr_arg(argv[0]));
                it != s_compute_buffers->end()) {
                val = it->second->count;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = val;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto cb_get_stride = [](void*, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        int32_t val = 0;
        if (argc >= 1) {
            if (auto it = s_compute_buffers->find(CpuComputeBuffer::ptr_arg(argv[0]));
                it != s_compute_buffers->end()) {
                val = it->second->stride;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = val;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct BurstSharedMemBlock {
        std::unique_ptr<uint8_t[]> storage;
        void* aligned = nullptr;
        size_t size = 0u;
    };
    static auto* s_burst_shared_mem = new std::unordered_map<std::string, BurstSharedMemBlock>();
    auto burst_get_shared_mem = [](void*, proscenia_script_host_t*, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        void* ptr = nullptr;
        if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const std::string key(static_cast<const char*>(argv[0].as.ptr), 16u);
            const uint32_t size =
                (argv[1].kind == PROSCENIA_VAL_U32)
                    ? argv[1].as.u32
                    : ((argv[1].kind == PROSCENIA_VAL_I32 && argv[1].as.i32 > 0)
                           ? static_cast<uint32_t>(argv[1].as.i32)
                           : 0u);
            uint32_t align =
                (argc >= 3 && argv[2].kind == PROSCENIA_VAL_U32 && argv[2].as.u32 > 0u)
                    ? argv[2].as.u32
                    : ((argc >= 3 && argv[2].kind == PROSCENIA_VAL_I32 && argv[2].as.i32 > 0)
                           ? static_cast<uint32_t>(argv[2].as.i32)
                           : 16u);
            constexpr uint32_t kMaxShared = 16u * 1024u * 1024u;
            if (size <= kMaxShared && align <= 4096u) {
                uint32_t pad = 16u;
                while (pad < align) pad <<= 1u;
                auto it = s_burst_shared_mem->find(key);
                if (it == s_burst_shared_mem->end() || it->second.size < size) {
                    const size_t need = static_cast<size_t>(size) + static_cast<size_t>(pad);
                    auto storage = std::make_unique<uint8_t[]>(need);
                    std::memset(storage.get(), 0, need);
                    const uintptr_t raw = reinterpret_cast<uintptr_t>(storage.get());
                    const uintptr_t aligned =
                        (raw + pad - 1u) & ~(static_cast<uintptr_t>(pad) - 1u);
                    // Preserve old allocation so any earlier Burst pointer stays valid.
                    if (it != s_burst_shared_mem->end()) {
                        static auto* s_retired = new std::vector<std::unique_ptr<uint8_t[]>>();
                        s_retired->push_back(std::move(it->second.storage));
                    }
                    (*s_burst_shared_mem)[key] =
                        BurstSharedMemBlock{std::move(storage), reinterpret_cast<void*>(aligned),
                                            static_cast<size_t>(size)};
                    ptr = reinterpret_cast<void*>(aligned);
                } else {
                    ptr = it->second.aligned;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = ptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto burst_null_ptr = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    static auto* s_job_refl_set = new std::unordered_set<uintptr_t>();
    auto jobs_create_refl_data = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        struct NativeJobReflData {
            uint64_t magic;
            proscenia_vm_gc_handle_t exec_delegate_gc;
        };
        auto* rec = new NativeJobReflData{0x554E49544A4F4231ULL, PROSCENIA_VM_HANDLE_NULL};
        s_job_refl_set->insert(reinterpret_cast<uintptr_t>(rec));
        // Unity 6 passes (type, type, jobType, managedJobFunction0, ...);
        // Unity 2018.2 passes (type, jobType, managedJobFunction0, managedJobFunction1, ...).
        if (h && h->vtable->retain_handle) {
            if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_OBJECT &&
                argv[3].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->retain_handle(h, argv[3].as.obj, 0, &rec->exec_delegate_gc);
            } else if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT &&
                       argv[2].as.obj != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->retain_handle(h, argv[2].as.obj, 0, &rec->exec_delegate_gc);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = rec;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto jobs_schedule_inj = [](void*, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        struct NativeJobReflData {
            uint64_t magic;
            proscenia_vm_gc_handle_t exec_delegate_gc;
        };
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            std::memset(argv[1].as.ptr, 0, 16u); // Completed JobHandle.
        }
        if (h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            h->vtable->resolve_handle && h->vtable->get_object_class && h->vtable->find_method &&
            h->vtable->invoke_method) {
            const auto* words = static_cast<const uintptr_t*>(argv[0].as.ptr);
            void* job_data_ptr = reinterpret_cast<void*>(words[0]);
            // Unity 2018.2 JobScheduleParameters layout:
            //   [0..1] JobHandle Dependency (16B), [2] ScheduleMode, [3] ReflectionData, [4] JobDataPtr
            // Newer layouts:
            //   [0] JobDataPtr, [1] ReflectionData, ...
            const NativeJobReflData* rec = nullptr;
            if (s_job_refl_set->contains(words[3])) {
                rec = reinterpret_cast<const NativeJobReflData*>(words[3]);
                job_data_ptr = reinterpret_cast<void*>(words[4]);
            } else if (s_job_refl_set->contains(words[1])) {
                rec = reinterpret_cast<const NativeJobReflData*>(words[1]);
                job_data_ptr = reinterpret_cast<void*>(words[0]);
            }
            if (rec && rec->exec_delegate_gc != PROSCENIA_VM_HANDLE_NULL && job_data_ptr) {
                proscenia_vm_object_t del_obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, rec->exec_delegate_gc, &del_obj) ==
                        PROSCENIA_SCRIPT_OK &&
                    del_obj != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_vm_class_t del_cls = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_method_t m_invoke = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->get_object_class(h, del_obj, &del_cls) == PROSCENIA_SCRIPT_OK &&
                        h->vtable->find_method(h, del_cls, "Invoke", 5u, &m_invoke) ==
                            PROSCENIA_SCRIPT_OK &&
                        m_invoke != PROSCENIA_VM_HANDLE_NULL) {
                        struct JobRanges {
                            int32_t batch_size = 1;
                            int32_t num_jobs = 1;
                            int32_t total_iteration_count = 1;
                            int32_t num_phases = 1;
                            int32_t indices_per_phase = 1;
                            int32_t start_index = 0;
                            int32_t phase = 0;
                            int32_t pad = 0;
                            void* phase_data = nullptr;
                        } ranges{};
                        proscenia_value_t jargs[5]{};
                        jargs[0].kind = PROSCENIA_VAL_PTR;
                        jargs[0].as.ptr = job_data_ptr;
                        jargs[1].kind = PROSCENIA_VAL_PTR;
                        jargs[1].as.ptr = nullptr;
                        jargs[2].kind = PROSCENIA_VAL_PTR;
                        jargs[2].as.ptr = nullptr;
                        jargs[3].kind = PROSCENIA_VAL_PTR;
                        jargs[3].as.ptr = &ranges;
                        jargs[4].kind = PROSCENIA_VAL_I32;
                        jargs[4].as.i32 = 0;
                        char eb[256] = {};
                        proscenia_error_buf_t err{eb, sizeof(eb)};
                        if (h->vtable->invoke_method(h, m_invoke, del_obj, 5u, jargs, nullptr,
                                                     &err) != PROSCENIA_SCRIPT_OK) {
                            log_message(LogLevel::Warning,
                                        std::string("JobsUtility.Schedule warning: ") + eb);
                        }
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto jobs_schedule_parallel_for_inj =
        [](void*, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        struct NativeJobReflData {
            uint64_t magic;
            proscenia_vm_gc_handle_t exec_delegate_gc;
        };
        if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
            std::memset(argv[3].as.ptr, 0, 16u); // Completed JobHandle.
        }
        const int32_t array_len = (argc >= 2) ? argv[1].as.i32 : 0;
        const int32_t batch_cnt = (argc >= 3 && argv[2].as.i32 > 0) ? argv[2].as.i32 : 1;
        if (array_len <= 0) return PROSCENIA_SCRIPT_OK;
        if (h && argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
            h->vtable->resolve_handle && h->vtable->get_object_class && h->vtable->find_method &&
            h->vtable->invoke_method) {
            const auto* words = static_cast<const uintptr_t*>(argv[0].as.ptr);
            void* job_data_ptr = reinterpret_cast<void*>(words[0]);
            const NativeJobReflData* rec = nullptr;
            if (s_job_refl_set->contains(words[3])) {
                rec = reinterpret_cast<const NativeJobReflData*>(words[3]);
                job_data_ptr = reinterpret_cast<void*>(words[4]);
            } else if (s_job_refl_set->contains(words[1])) {
                rec = reinterpret_cast<const NativeJobReflData*>(words[1]);
                job_data_ptr = reinterpret_cast<void*>(words[0]);
            }
            if (rec && rec->exec_delegate_gc != PROSCENIA_VM_HANDLE_NULL && job_data_ptr) {
                proscenia_vm_object_t del_obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, rec->exec_delegate_gc, &del_obj) ==
                        PROSCENIA_SCRIPT_OK &&
                    del_obj != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_vm_class_t del_cls = PROSCENIA_VM_HANDLE_NULL;
                    proscenia_vm_method_t m_invoke = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->get_object_class(h, del_obj, &del_cls) == PROSCENIA_SCRIPT_OK &&
                        h->vtable->find_method(h, del_cls, "Invoke", 5u, &m_invoke) ==
                            PROSCENIA_SCRIPT_OK &&
                        m_invoke != PROSCENIA_VM_HANDLE_NULL) {
                        struct JobRanges {
                            int32_t batch_size = 1;
                            int32_t num_jobs = 1;
                            int32_t total_iteration_count = 1;
                            int32_t num_phases = 1;
                            int32_t indices_per_phase = 1;
                            int32_t start_index = 0;
                            int32_t phase = 0;
                            int32_t pad = 0;
                            void* phase_data = nullptr;
                        } ranges{};
                        ranges.batch_size = batch_cnt;
                        ranges.total_iteration_count = array_len;
                        ranges.indices_per_phase = array_len;
                        ranges.start_index = 0;
                        proscenia_value_t jargs[5]{};
                        jargs[0].kind = PROSCENIA_VAL_PTR;
                        jargs[0].as.ptr = job_data_ptr;
                        jargs[1].kind = PROSCENIA_VAL_PTR;
                        jargs[1].as.ptr = nullptr;
                        jargs[2].kind = PROSCENIA_VAL_PTR;
                        jargs[2].as.ptr = nullptr;
                        jargs[3].kind = PROSCENIA_VAL_PTR;
                        jargs[3].as.ptr = &ranges;
                        jargs[4].kind = PROSCENIA_VAL_I32;
                        jargs[4].as.i32 = 0;
                        char eb[256] = {};
                        proscenia_error_buf_t err{eb, sizeof(eb)};
                        if (h->vtable->invoke_method(h, m_invoke, del_obj, 5u, jargs, nullptr,
                                                     &err) != PROSCENIA_SCRIPT_OK) {
                            log_message(LogLevel::Warning,
                                        std::string("JobsUtility.ScheduleParallelFor warning: ") +
                                            eb);
                        }
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto jobs_get_work_stealing_range =
        [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = 0;
        }
        if (argc < 4 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
            argv[2].kind != PROSCENIA_VAL_PTR || !argv[2].as.ptr ||
            argv[3].kind != PROSCENIA_VAL_PTR || !argv[3].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        struct JobRanges {
            int32_t batch_size;
            int32_t num_jobs;
            int32_t total_iteration_count;
            int32_t num_phases;
            int32_t indices_per_phase;
            int32_t start_index;
            int32_t phase;
            int32_t pad;
            void* phase_data;
        };
        auto* r = static_cast<JobRanges*>(argv[0].as.ptr);
        if (r->start_index < r->total_iteration_count) {
            const int32_t b = r->start_index;
            const int32_t e = r->total_iteration_count;
            r->start_index = e;
            std::memcpy(argv[2].as.ptr, &b, sizeof(b));
            std::memcpy(argv[3].as.ptr, &e, sizeof(e));
            if (out_res) out_res->as.b = 1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto jobs_complete_noop = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                 proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_mouse_pos = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t*,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const float p[3]{self ? self->input_.mouse_x : 0.0f,
                             self ? self->input_.mouse_y : 0.0f, 0.0f};
            std::memcpy(argv[0].as.ptr, p, sizeof(p));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_scroll_delta = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t*,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            const float d[2]{self ? self->input_.scroll_x : 0.0f,
                             self ? self->input_.scroll_y : 0.0f};
            std::memcpy(argv[0].as.ptr, d, sizeof(d));
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_mouse_btn = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int btn = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && btn >= 0 && btn < 5 && self->input_.mouse_held[btn]) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_mouse_btn_down = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int btn = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && btn >= 0 && btn < 5 && self->input_.mouse_down[btn]) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_mouse_btn_up = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int btn = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && btn >= 0 && btn < 5 && self->input_.mouse_up[btn]) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_touch_count = [](void* ud, proscenia_script_host_t*, uint32_t,
                                 const proscenia_value_t*, proscenia_value_t* out_res,
                                 proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
#if defined(__ANDROID__)
            const bool active =
                self && (self->input_.mouse_held[0] || self->input_.mouse_down[0] ||
                         self->input_.mouse_up[0]);
            out_res->as.i32 = active ? 1 : 0;
#else
            (void)self;
            out_res->as.i32 = 0;
#endif
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_touch_supported = [](void*, proscenia_script_host_t*, uint32_t,
                                     const proscenia_value_t*, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
#if defined(__ANDROID__)
            out_res->as.b = 1u;
#else
            out_res->as.b = 0u;
#endif
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_get_touch_injected = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                                        const proscenia_value_t* argv, proscenia_value_t*,
                                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Sequential blittable UnityEngine.Touch fields (public API: fingerId, position,
        // rawPosition, deltaPosition, deltaTime, tapCount, phase, type, pressure,
        // maximumPossiblePressure, radius, radiusVariance, altitudeAngle, azimuthAngle).
        struct NativeTouch {
            int32_t finger_id;
            float pos_x;
            float pos_y;
            float raw_x;
            float raw_y;
            float delta_x;
            float delta_y;
            float delta_time;
            int32_t tap_count;
            int32_t phase;
            int32_t type;
            float pressure;
            float max_pressure;
            float radius;
            float radius_variance;
            float altitude_angle;
            float azimuth_angle;
        };
        static_assert(sizeof(NativeTouch) == 68u, "UnityEngine.Touch ABI size mismatch");
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
            return PROSCENIA_SCRIPT_OK;
        }
        NativeTouch t{};
        const int32_t idx = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32 : -1;
        const bool active =
            self && idx == 0 &&
            (self->input_.mouse_held[0] || self->input_.mouse_down[0] || self->input_.mouse_up[0]);
        if (active) {
            const float dx = self->input_.mouse_x - self->input_.prev_mouse_x;
            const float dy = self->input_.mouse_y - self->input_.prev_mouse_y;
            int32_t phase = 2; // Stationary
            if (self->input_.mouse_down[0]) phase = 0;      // Began
            else if (self->input_.mouse_up[0]) phase = 3;   // Ended
            else if (self->input_.touch_moved || std::fabs(dx) > 0.5f || std::fabs(dy) > 0.5f) {
                phase = 1; // Moved
            }
            t.finger_id = 0;
            t.pos_x = self->input_.mouse_x;
            t.pos_y = self->input_.mouse_y;
            t.raw_x = self->input_.touch_down_x;
            t.raw_y = self->input_.touch_down_y;
            t.delta_x = dx;
            t.delta_y = dy;
            t.delta_time = 1.0f / 60.0f;
            t.tap_count = 1;
            t.phase = phase;
            t.type = 0; // TouchType.Direct
            t.pressure = 1.0f;
            t.max_pressure = 1.0f;
        }
        std::memcpy(argv[1].as.ptr, &t, sizeof(t));
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_key_held = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int key = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->input_.keys_held.contains(key)) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_key_down = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int key = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->input_.keys_down.contains(key)) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_key_up = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const int key = (argc >= 1) ? argv[0].as.i32 : 0;
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->input_.keys_up.contains(key)) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct LegacyInputOps {
        static std::string read_name(proscenia_script_host_t* h, const proscenia_value_t& v) {
            if (v.kind == PROSCENIA_VAL_UTF8_VIEW && v.as.utf8.data && v.as.utf8.length > 0u) {
                return std::string(v.as.utf8.data, v.as.utf8.length);
            }
            if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL && h) {
                return read_managed_string_utf8(h, v.as.obj, 128u);
            }
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                const auto* span = static_cast<const ManagedSpanWrapper*>(v.as.ptr);
                if (span->begin && span->length > 0 && span->length <= 128) {
                    const auto* u16 = static_cast<const char16_t*>(span->begin);
                    std::string out;
                    out.reserve(static_cast<size_t>(span->length));
                    for (int32_t i = 0; i < span->length; ++i) {
                        const char16_t ch = u16[i];
                        if (ch < 0x80u) out.push_back(static_cast<char>(ch));
                    }
                    return out;
                }
            }
            return {};
        }
        static int map_key_name(const std::string& raw) {
            std::string s = to_lower_ascii(raw);
            if (s.size() == 1u) {
                const unsigned char ch = static_cast<unsigned char>(s[0]);
                if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) return static_cast<int>(ch);
            }
            if (s == "space") return 32;
            if (s == "escape") return 27;
            if (s == "return" || s == "enter") return 13;
            if (s == "tab") return 9;
            if (s == "backspace") return 8;
            if (s == "up") return 273;
            if (s == "down") return 274;
            if (s == "right") return 275;
            if (s == "left") return 276;
            if (s == "left shift") return 304;
            if (s == "right shift") return 303;
            if (s == "left ctrl") return 306;
            if (s == "right ctrl") return 305;
            if (s == "left alt") return 308;
            if (s == "right alt") return 307;
            return 0;
        }
        static bool button_matches(const std::string& name,
                                   const std::unordered_set<int>& keys,
                                   const bool mouse[3]) noexcept {
            if (name == "Submit") {
                return keys.contains(13) || keys.contains(271) || keys.contains(32);
            }
            if (name == "Cancel") return keys.contains(27);
            if (name == "Jump") return keys.contains(32);
            if (name == "Fire1") return mouse[0] || keys.contains(306);
            if (name == "Fire2") return mouse[1] || keys.contains(308);
            if (name == "Fire3") return mouse[2] || keys.contains(304);
            if (name == "Horizontal") {
                return keys.contains(97) || keys.contains(100) || keys.contains(275) ||
                       keys.contains(276);
            }
            if (name == "Vertical") {
                return keys.contains(119) || keys.contains(115) || keys.contains(273) ||
                       keys.contains(274);
            }
            return false;
        }
        static proscenia_script_status_t get_axis(void* ud, proscenia_script_host_t* h,
                                                  uint32_t argc, const proscenia_value_t* argv,
                                                  proscenia_value_t* out_res,
                                                  proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            float val = 0.0f;
            if (self && argc >= 1) {
                const std::string name = read_name(h, argv[0]);
                const auto& k = self->input_.keys_held;
                if (name == "Horizontal") {
                    if (k.contains(100) || k.contains(275)) val += 1.0f;
                    if (k.contains(97) || k.contains(276)) val -= 1.0f;
                } else if (name == "Vertical") {
                    if (k.contains(119) || k.contains(273)) val += 1.0f;
                    if (k.contains(115) || k.contains(274)) val -= 1.0f;
                } else if (name == "Mouse ScrollWheel") {
                    val = self->input_.scroll_y;
                } else if (name == "Fire1") {
                    val = (self->input_.mouse_held[0] || k.contains(306)) ? 1.0f : 0.0f;
                } else if (name == "Fire2") {
                    val = (self->input_.mouse_held[1] || k.contains(308)) ? 1.0f : 0.0f;
                } else if (name == "Fire3") {
                    val = (self->input_.mouse_held[2] || k.contains(304)) ? 1.0f : 0.0f;
                } else if (name == "Jump") {
                    val = k.contains(32) ? 1.0f : 0.0f;
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_F32;
                out_res->as.f32 = val;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_button(void* ud, proscenia_script_host_t* h,
                                                    uint32_t argc, const proscenia_value_t* argv,
                                                    proscenia_value_t* out_res,
                                                    proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            const bool hit = (self && argc >= 1) &&
                             button_matches(read_name(h, argv[0]), self->input_.keys_held,
                                            self->input_.mouse_held);
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = hit ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_button_down(void* ud, proscenia_script_host_t* h,
                                                         uint32_t argc,
                                                         const proscenia_value_t* argv,
                                                         proscenia_value_t* out_res,
                                                         proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            const bool hit = (self && argc >= 1) &&
                             button_matches(read_name(h, argv[0]), self->input_.keys_down,
                                            self->input_.mouse_down);
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = hit ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_button_up(void* ud, proscenia_script_host_t* h,
                                                       uint32_t argc,
                                                       const proscenia_value_t* argv,
                                                       proscenia_value_t* out_res,
                                                       proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            const bool hit = (self && argc >= 1) &&
                             button_matches(read_name(h, argv[0]), self->input_.keys_up,
                                            self->input_.mouse_up);
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = hit ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t key_str_held(void* ud, proscenia_script_host_t* h,
                                                      uint32_t argc, const proscenia_value_t* argv,
                                                      proscenia_value_t* out_res,
                                                      proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            const int kc = (argc >= 1) ? map_key_name(read_name(h, argv[0])) : 0;
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = (self && kc != 0 && self->input_.keys_held.contains(kc)) ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t key_str_down(void* ud, proscenia_script_host_t* h,
                                                      uint32_t argc, const proscenia_value_t* argv,
                                                      proscenia_value_t* out_res,
                                                      proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            const int kc = (argc >= 1) ? map_key_name(read_name(h, argv[0])) : 0;
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = (self && kc != 0 && self->input_.keys_down.contains(kc)) ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t key_str_up(void* ud, proscenia_script_host_t* h,
                                                    uint32_t argc, const proscenia_value_t* argv,
                                                    proscenia_value_t* out_res,
                                                    proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            const int kc = (argc >= 1) ? map_key_name(read_name(h, argv[0])) : 0;
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = (self && kc != 0 && self->input_.keys_up.contains(kc)) ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    auto legacy_any_key = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                             proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool any = false;
        if (self) {
            any = !self->input_.keys_held.empty();
            for (bool b : self->input_.mouse_held) any = any || b;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = any ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_empty_span = [](void*, proscenia_script_host_t*, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        static const char16_t kEmpty[] = u"";
        if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[0].as.ptr);
            span->begin = kEmpty;
            span->length = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto legacy_any_key_down = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                                  proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (self && self->input_.any_key_down) ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    // Generic UnityEngine.LowLevel.PlayerLoop internal callbacks (Wait: Unity 6000.x uses
    // GetDefaultPlayerLoopInternal / GetCurrentPlayerLoopInternal / SetPlayerLoopInternal).
    static const proscenia_icall_fn player_loop_get_default = [](void* ud, proscenia_script_host_t* h, uint32_t,
                                      const proscenia_value_t*, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (!self || !h || !h->vtable->create_object || !h->vtable->create_object_array ||
            !h->vtable->find_method || !h->vtable->invoke_method ||
            !h->vtable->get_serializable_fields || !h->vtable->set_field_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->cls_player_loop_internal_ == PROSCENIA_VM_HANDLE_NULL) {
            return PROSCENIA_SCRIPT_OK;
        }
        const proscenia_vm_class_t sys_type_cls =
            self->resolve_class(h, "mscorlib", "System", "Type");
        proscenia_vm_method_t m_get_type = PROSCENIA_VM_HANDLE_NULL;
        if (sys_type_cls != PROSCENIA_VM_HANDLE_NULL) {
            (void)h->vtable->find_method(h, sys_type_cls, "GetType", 1u, &m_get_type);
        }
        auto resolve_sys_type = [&](const char* aqname) -> proscenia_vm_object_t {
            if (m_get_type == PROSCENIA_VM_HANDLE_NULL || !aqname) return PROSCENIA_VM_HANDLE_NULL;
            proscenia_value_t arg{};
            arg.kind = PROSCENIA_VAL_UTF8_VIEW;
            arg.as.utf8 = {aqname, std::strlen(aqname)};
            proscenia_value_t res{};
            char ebuf[128] = {};
            proscenia_error_buf_t eb{ebuf, sizeof(ebuf)};
            if (h->vtable->invoke_method(h, m_get_type, PROSCENIA_VM_HANDLE_NULL, 1u, &arg, &res,
                                         &eb) == PROSCENIA_SCRIPT_OK &&
                res.kind == PROSCENIA_VAL_OBJECT) {
                return res.as.obj;
            }
            return PROSCENIA_VM_HANDLE_NULL;
        };
        // Include all 8 standard Unity 6 PlayerLoop phases (including TimeUpdate) with one real
        // UnityEngine.PlayerLoop child type under each so UniTask/Naninovel/LitMotion never hit
        // null subSystemList or null subSystem.type (e.g. SynchronizationContext lookup).
        static const char* kPhases[] = {
            nullptr,
            "UnityEngine.PlayerLoop.TimeUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.TimeUpdate+WaitForLastPresentationAndUpdateTime, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.Initialization, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.Initialization+SynchronizeState, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.EarlyUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.EarlyUpdate+ScriptRunDelayedStartupFrame, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.FixedUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.FixedUpdate+ScriptRunBehaviourFixedUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.PreUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.PreUpdate+SendMouseEvents, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.Update, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.Update+ScriptRunBehaviourUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.PreLateUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.PreLateUpdate+ScriptRunBehaviourLateUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.PostLateUpdate, UnityEngine.CoreModule",
            "UnityEngine.PlayerLoop.PostLateUpdate+PlayerSendFrameComplete, UnityEngine.CoreModule",
        };
        constexpr size_t kCount = sizeof(kPhases) / sizeof(kPhases[0]);
        std::vector<proscenia_vm_object_t> types(kCount, PROSCENIA_VM_HANDLE_NULL);
        for (size_t i = 0; i < kCount; ++i) {
            if (kPhases[i]) {
                types[i] = resolve_sys_type(kPhases[i]);
            }
        }
        // Allocate an unboxed PlayerLoopSystemInternal[kCount] array and populate each element
        // in-place (lc_create_object_array with items==nullptr only allocates the SZArray).
        proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
        if (h->vtable->create_object_array(h, self->cls_player_loop_internal_, nullptr, kCount,
                                           &arr, out_err) != PROSCENIA_SCRIPT_OK ||
            arr == PROSCENIA_VM_HANDLE_NULL || !h->vtable->get_array_data) {
            return PROSCENIA_SCRIPT_OK;
        }
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, arr, &raw, &len, &esz) == PROSCENIA_SCRIPT_OK && raw &&
            len == kCount && esz >= 36u) {
            auto* dst = const_cast<uint8_t*>(static_cast<const uint8_t*>(raw));
            std::memset(dst, 0, len * esz);
            for (size_t i = 0; i < len; ++i) {
                uint8_t* elem = dst + i * esz;
                void* tptr = reinterpret_cast<void*>(static_cast<uintptr_t>(types[i]));
                std::memcpy(elem, &tptr, sizeof(void*));
                int32_t num_sub = 0;
                if (i == 0) num_sub = static_cast<int32_t>(kCount - 1u);
                else if (i % 2u == 1u) num_sub = 1;
                std::memcpy(elem + 32u, &num_sub, sizeof(int32_t));
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = arr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto player_loop_get_current = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && self->current_player_loop_gc_ != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->resolve_handle) {
            proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, self->current_player_loop_gc_, &resolved) ==
                    PROSCENIA_SCRIPT_OK &&
                resolved != PROSCENIA_VM_HANDLE_NULL) {
                if (out_res) {
                    out_res->kind = PROSCENIA_VAL_OBJECT;
                    out_res->as.obj = resolved;
                }
                return PROSCENIA_SCRIPT_OK;
            }
        }
        return player_loop_get_default(ud, h, argc, argv, out_res, out_err);
    };
    auto player_loop_set_current = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t*,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || argv[0].kind != PROSCENIA_VAL_OBJECT ||
            argv[0].as.obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable->get_array_data ||
            !h->vtable->retain_handle) {
            return PROSCENIA_SCRIPT_OK;
        }
        const void* raw = nullptr;
        size_t len = 0, esz = 0;
        if (h->vtable->get_array_data(h, argv[0].as.obj, &raw, &len, &esz) != PROSCENIA_SCRIPT_OK ||
            !raw || len == 0 || esz < sizeof(void*) * 2u) {
            return PROSCENIA_SCRIPT_OK;
        }
        if (self->current_player_loop_gc_ != PROSCENIA_VM_HANDLE_NULL &&
            h->vtable->release_handle) {
            h->vtable->release_handle(h, self->current_player_loop_gc_);
            self->current_player_loop_gc_ = PROSCENIA_VM_HANDLE_NULL;
        }
        (void)h->vtable->retain_handle(h, argv[0].as.obj, 0, &self->current_player_loop_gc_);
        // Release old retained delegates before installing the new loop.
        if (h->vtable->release_handle) {
            for (auto& plc : self->player_loop_callbacks_) {
                if (plc.delegate_gc != PROSCENIA_VM_HANDLE_NULL) {
                    h->vtable->release_handle(h, plc.delegate_gc);
                }
            }
        }
        self->player_loop_callbacks_.clear();
        // Unity PlayerLoopSystemInternal layout (64-bit):
        // [0] Type type, [8] UpdateFunction updateDelegate, [16] IntPtr updateFunction,
        // [24] IntPtr loopConditionFunction, [32] int numSubSystems.
        const auto* base = static_cast<const uint8_t*>(raw);
        for (size_t i = 0; i < len; ++i) {
            const uint8_t* elem = base + i * esz;
            void* del_ptr = nullptr;
            std::memcpy(&del_ptr, elem + sizeof(void*), sizeof(void*));
            if (!del_ptr) continue;
            auto del_obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(del_ptr));
            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->retain_handle(h, del_obj, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                self->player_loop_callbacks_.push_back({gh, "loop#" + std::to_string(i)});
            }
        }
        log_message(LogLevel::Info, "PlayerLoop.SetPlayerLoopInternal installed " +
                                        std::to_string(self->player_loop_callbacks_.size()) +
                                        " delegates (nodes=" + std::to_string(len) + ")");
        return PROSCENIA_SCRIPT_OK;
    };
    auto time_fixed_delta = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                               proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_F32;
            out_res->as.f32 = 0.02f;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto motion_is_looping = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool loop = true;
        if (self && argc >= 1) {
            if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->anim_clips_.find(nat); it != self->anim_clips_.end()) {
                    loop = it->second.looping;
                }
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = loop ? 1 : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };

    struct Physics2DOps {
        struct UnityContactFilter2D {
            uint8_t use_triggers = 0;
            uint8_t use_layer_mask = 0;
            uint8_t use_depth = 0;
            uint8_t use_outside_depth = 0;
            uint8_t use_normal_angle = 0;
            uint8_t use_outside_normal_angle = 0;
            uint8_t pad[2]{0, 0};
            int32_t layer_mask = -1;
            float min_depth = -1e30f;
            float max_depth = 1e30f;
            float min_normal_angle = 0.0f;
            float max_normal_angle = 359.9999f;
        };
        static Vec2& gravity() noexcept {
            static Vec2 g{0.0f, -9.81f};
            return g;
        }
        static Vec2 read_vec2(const proscenia_value_t& v) noexcept {
            Vec2 out{0.0f, 0.0f};
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                std::memcpy(&out, v.as.ptr, sizeof(Vec2));
            } else if (v.kind == PROSCENIA_VAL_VEC2) {
                out = {v.as.v2.x, v.as.v2.y};
            }
            return out;
        }
        static bool is_collider2d_cid(int32_t cid) noexcept {
            return cid == 58 || cid == 60 || cid == 61 || cid == 66 || cid == 68 || cid == 70;
        }
        static bool is_collider_simulated(const NativeAssetObject* col) noexcept {
            if (!col || !col->owner_go) return false;
            int guard = 0;
            for (const NativeAssetObject* cur = col->owner_go; cur && guard++ < 32;) {
                for (const auto* c : cur->components) {
                    if (c && !c->destroyed && c->class_id == 50) {
                        return c->rb2d_simulated;
                    }
                }
                cur = (cur->transform && cur->transform->parent) ? cur->transform->parent->owner_go
                                                                 : nullptr;
            }
            return true;
        }
        static bool filter_allows(const NativeAssetObject* col,
                                  const UnityContactFilter2D* filter) noexcept {
            if (!col || !col->owner_go) return false;
            if (!filter) return true;
            if (!filter->use_triggers && col->col2d_is_trigger) return false;
            if (filter->use_layer_mask) {
                const uint32_t layer = col->owner_go->layer;
                if (layer < 32u && ((static_cast<uint32_t>(filter->layer_mask) & (1u << layer)) == 0u)) {
                    return false;
                }
            }
            return true;
        }
        static void collider_world_geom(UnityObjectBridge* self, const NativeAssetObject* col,
                                        Vec2& out_center, Vec2& out_half, float& out_radius,
                                        bool& out_is_circle) noexcept {
            out_center = col->col2d_offset;
            float sx = 1.0f, sy = 1.0f;
            if (col->owner_go && col->owner_go->transform) {
                TransformWorldOps::Mat4 l2w{};
                Quat qw = Quat::identity();
                TransformWorldOps::compute_matrix(self, col->owner_go->transform, l2w, qw);
                out_center.x = static_cast<float>(l2w.m[12] + col->col2d_offset.x * l2w.m[0] +
                                                  col->col2d_offset.y * l2w.m[4]);
                out_center.y = static_cast<float>(l2w.m[13] + col->col2d_offset.x * l2w.m[1] +
                                                  col->col2d_offset.y * l2w.m[5]);
                sx = static_cast<float>(
                    std::sqrt(l2w.m[0] * l2w.m[0] + l2w.m[1] * l2w.m[1] + l2w.m[2] * l2w.m[2]));
                sy = static_cast<float>(
                    std::sqrt(l2w.m[4] * l2w.m[4] + l2w.m[5] * l2w.m[5] + l2w.m[6] * l2w.m[6]));
            }
            out_is_circle = (col->class_id == 58);
            if (out_is_circle) {
                out_radius = col->col2d_radius * std::max(std::fabs(sx), std::fabs(sy));
                out_half = {out_radius, out_radius};
            } else {
                out_half = {col->col2d_size.x * 0.5f * std::fabs(sx),
                            col->col2d_size.y * 0.5f * std::fabs(sy)};
                out_radius = std::max(out_half.x, out_half.y);
            }
        }
        static void collect_overlap_circle(UnityObjectBridge* self, proscenia_script_host_t* h,
                                           Vec2 center, float radius,
                                           const UnityContactFilter2D* filter,
                                           std::vector<proscenia_vm_object_t>& out_objs) {
            if (!self || !h || !h->vtable || !h->vtable->resolve_handle) return;
            const float r = std::max(0.0f, radius);
            for (const auto& up : self->objects_) {
                const NativeAssetObject* col = up.get();
                if (!col || col->destroyed || col->is_prefab_template || !col->enabled ||
                    !is_collider2d_cid(col->class_id) || !col->owner_go ||
                    !is_go_hierarchy_active(col->owner_go) || !is_collider_simulated(col) ||
                    col->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                if (!filter_allows(col, filter)) continue;
                Vec2 cc{}, ch{};
                float cr = 0.0f;
                bool is_circle = false;
                collider_world_geom(self, col, cc, ch, cr, is_circle);
                bool hit = false;
                if (is_circle) {
                    const float dx = center.x - cc.x;
                    const float dy = center.y - cc.y;
                    const float rr = r + cr;
                    hit = (dx * dx + dy * dy <= rr * rr);
                } else {
                    const float cx = std::clamp(center.x, cc.x - ch.x, cc.x + ch.x);
                    const float cy = std::clamp(center.y, cc.y - ch.y, cc.y + ch.y);
                    const float dx = center.x - cx;
                    const float dy = center.y - cy;
                    hit = (dx * dx + dy * dy <= r * r);
                }
                if (!hit) continue;
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, col->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    out_objs.push_back(obj);
                }
            }
        }
        static void collect_overlap_box(UnityObjectBridge* self, proscenia_script_host_t* h,
                                        Vec2 center, Vec2 size, const UnityContactFilter2D* filter,
                                        std::vector<proscenia_vm_object_t>& out_objs) {
            if (!self || !h || !h->vtable || !h->vtable->resolve_handle) return;
            const Vec2 bh{std::fabs(size.x) * 0.5f, std::fabs(size.y) * 0.5f};
            for (const auto& up : self->objects_) {
                const NativeAssetObject* col = up.get();
                if (!col || col->destroyed || col->is_prefab_template || !col->enabled ||
                    !is_collider2d_cid(col->class_id) || !col->owner_go ||
                    !is_go_hierarchy_active(col->owner_go) || !is_collider_simulated(col) ||
                    col->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                    continue;
                }
                if (!filter_allows(col, filter)) continue;
                Vec2 cc{}, ch{};
                float cr = 0.0f;
                bool is_circle = false;
                collider_world_geom(self, col, cc, ch, cr, is_circle);
                bool hit = false;
                if (is_circle) {
                    const float cx = std::clamp(cc.x, center.x - bh.x, center.x + bh.x);
                    const float cy = std::clamp(cc.y, center.y - bh.y, center.y + bh.y);
                    const float dx = cc.x - cx;
                    const float dy = cc.y - cy;
                    hit = (dx * dx + dy * dy <= cr * cr);
                } else {
                    hit = (std::fabs(center.x - cc.x) <= bh.x + ch.x) &&
                          (std::fabs(center.y - cc.y) <= bh.y + ch.y);
                }
                if (!hit) continue;
                proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, col->gc_handle, &obj) == PROSCENIA_SCRIPT_OK &&
                    obj != PROSCENIA_VM_HANDLE_NULL) {
                    out_objs.push_back(obj);
                }
            }
        }
        static const UnityContactFilter2D* read_filter(const proscenia_value_t& v,
                                                       UnityContactFilter2D& storage) noexcept {
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                std::memcpy(&storage, v.as.ptr, sizeof(UnityContactFilter2D));
                return &storage;
            }
            return nullptr;
        }
        static void make_collider_array(UnityObjectBridge* self, proscenia_script_host_t* h,
                                        const std::vector<proscenia_vm_object_t>& items,
                                        proscenia_value_t* out_res, proscenia_error_buf_t* out_err) {
            if (!out_res) return;
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            if (!self || !h || !h->vtable || !h->vtable->create_object_array) return;
            const proscenia_vm_class_t cls =
                self->resolve_class(h, "UnityEngine.Physics2DModule", "UnityEngine", "Collider2D");
            if (cls == PROSCENIA_VM_HANDLE_NULL) return;
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, cls, items.empty() ? nullptr : items.data(),
                                               items.size(), &arr, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        static int32_t fill_collider_list(proscenia_script_host_t* h,
                                          proscenia_vm_object_t list_obj,
                                          const std::vector<proscenia_vm_object_t>& items) {
            if (!h || list_obj == PROSCENIA_VM_HANDLE_NULL || !h->vtable ||
                !h->vtable->get_object_class || !h->vtable->find_method ||
                !h->vtable->invoke_method) {
                return 0;
            }
            proscenia_vm_class_t list_cls = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->get_object_class(h, list_obj, &list_cls) != PROSCENIA_SCRIPT_OK ||
                list_cls == PROSCENIA_VM_HANDLE_NULL) {
                return 0;
            }
            proscenia_vm_method_t m_clear = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_method_t m_add = PROSCENIA_VM_HANDLE_NULL;
            (void)h->vtable->find_method(h, list_cls, "Clear", 0u, &m_clear);
            (void)h->vtable->find_method(h, list_cls, "Add", 1u, &m_add);
            if (m_clear != PROSCENIA_VM_HANDLE_NULL) {
                (void)h->vtable->invoke_method(h, m_clear, list_obj, 0u, nullptr, nullptr, nullptr);
            }
            if (m_add == PROSCENIA_VM_HANDLE_NULL) return 0;
            int32_t added = 0;
            for (auto obj : items) {
                proscenia_value_t arg{};
                arg.kind = PROSCENIA_VAL_OBJECT;
                arg.as.obj = obj;
                if (h->vtable->invoke_method(h, m_add, list_obj, 1u, &arg, nullptr, nullptr) ==
                    PROSCENIA_SCRIPT_OK) {
                    ++added;
                }
            }
            return added;
        }
        static proscenia_script_status_t get_default_scene(void*, proscenia_script_host_t*,
                                                           uint32_t argc,
                                                           const proscenia_value_t* argv,
                                                           proscenia_value_t* out_res,
                                                           proscenia_error_buf_t*) {
            const int32_t handle = 1;
            if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(argv[0].as.ptr, &handle, sizeof(handle));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = handle;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_gravity(void*, proscenia_script_host_t*, uint32_t argc,
                                                     const proscenia_value_t* argv,
                                                     proscenia_value_t* out_res,
                                                     proscenia_error_buf_t*) {
            const Vec2 g = gravity();
            if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(argv[0].as.ptr, &g, sizeof(Vec2));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_VEC2;
                out_res->as.v2 = {g.x, g.y};
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t set_gravity(void*, proscenia_script_host_t*, uint32_t argc,
                                                     const proscenia_value_t* argv,
                                                     proscenia_value_t*, proscenia_error_buf_t*) {
            if (argc >= 1) gravity() = read_vec2(argv[0]);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t create_legacy_filter(void*, proscenia_script_host_t*,
                                                              uint32_t argc,
                                                              const proscenia_value_t* argv,
                                                              proscenia_value_t* out_res,
                                                              proscenia_error_buf_t*) {
            UnityContactFilter2D f{};
            f.use_triggers = 1;
            f.use_layer_mask = 1;
            if (argc >= 1) f.layer_mask = argv[0].as.i32;
            if (argc >= 2) {
                f.min_depth = argv[1].as.f32;
                f.use_depth = 1;
            }
            if (argc >= 3) {
                f.max_depth = argv[2].as.f32;
                f.use_depth = 1;
            }
            if (argc >= 4 && argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
                std::memcpy(argv[3].as.ptr, &f, sizeof(f));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_BYTES;
                out_res->as.bytes.size = static_cast<uint32_t>(sizeof(f));
                std::memcpy(out_res->as.bytes.data, &f, sizeof(f));
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t minus_one_i32(void*, proscenia_script_host_t*, uint32_t,
                                                       const proscenia_value_t*,
                                                       proscenia_value_t* out_res,
                                                       proscenia_error_buf_t*) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = -1;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t zero_i32(void*, proscenia_script_host_t*, uint32_t,
                                                  const proscenia_value_t*,
                                                  proscenia_value_t* out_res,
                                                  proscenia_error_buf_t*) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_circle_one(void* ud, proscenia_script_host_t* h,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t* out_res,
                                                            proscenia_error_buf_t*) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
            UnityContactFilter2D storage{};
            const auto* filter = (argc >= 4) ? read_filter(argv[3], storage) : nullptr;
            std::vector<proscenia_vm_object_t> items;
            collect_overlap_circle(self, h, read_vec2(argv[1]), argv[2].as.f32, filter, items);
            if (!items.empty() && out_res) out_res->as.obj = items.front();
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_circle_all(void* ud, proscenia_script_host_t* h,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t* out_res,
                                                            proscenia_error_buf_t* out_err) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            std::vector<proscenia_vm_object_t> items;
            if (self && argc >= 2) {
                const int32_t mask = (argc >= 3) ? argv[2].as.i32 : -1;
                UnityContactFilter2D f{};
                f.use_triggers = 1;
                f.use_layer_mask = 1;
                f.layer_mask = mask;
                collect_overlap_circle(self, h, read_vec2(argv[0]), argv[1].as.f32, &f, items);
            }
            make_collider_array(self, h, items, out_res, out_err);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_circle_list(void* ud, proscenia_script_host_t* h,
                                                             uint32_t argc,
                                                             const proscenia_value_t* argv,
                                                             proscenia_value_t* out_res,
                                                             proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            int32_t count = 0;
            if (self && argc >= 5 && argv[4].kind == PROSCENIA_VAL_OBJECT) {
                UnityContactFilter2D storage{};
                const auto* filter = read_filter(argv[3], storage);
                std::vector<proscenia_vm_object_t> items;
                collect_overlap_circle(self, h, read_vec2(argv[1]), argv[2].as.f32, filter, items);
                count = fill_collider_list(h, argv[4].as.obj, items);
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = count;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_box_one(void* ud, proscenia_script_host_t* h,
                                                         uint32_t argc,
                                                         const proscenia_value_t* argv,
                                                         proscenia_value_t* out_res,
                                                         proscenia_error_buf_t*) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
            UnityContactFilter2D storage{};
            const auto* filter = (argc >= 5) ? read_filter(argv[4], storage) : nullptr;
            std::vector<proscenia_vm_object_t> items;
            collect_overlap_box(self, h, read_vec2(argv[1]), read_vec2(argv[2]), filter, items);
            if (!items.empty() && out_res) out_res->as.obj = items.front();
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_box_all(void* ud, proscenia_script_host_t* h,
                                                         uint32_t argc,
                                                         const proscenia_value_t* argv,
                                                         proscenia_value_t* out_res,
                                                         proscenia_error_buf_t* out_err) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            std::vector<proscenia_vm_object_t> items;
            if (self && argc >= 2) {
                UnityContactFilter2D f{};
                f.use_triggers = 1;
                f.use_layer_mask = 1;
                f.layer_mask = (argc >= 4) ? argv[3].as.i32 : -1;
                collect_overlap_box(self, h, read_vec2(argv[0]), read_vec2(argv[1]), &f, items);
            }
            make_collider_array(self, h, items, out_res, out_err);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_box_list(void* ud, proscenia_script_host_t* h,
                                                          uint32_t argc,
                                                          const proscenia_value_t* argv,
                                                          proscenia_value_t* out_res,
                                                          proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            int32_t count = 0;
            if (self && argc >= 6 && argv[5].kind == PROSCENIA_VAL_OBJECT) {
                UnityContactFilter2D storage{};
                const auto* filter = read_filter(argv[4], storage);
                std::vector<proscenia_vm_object_t> items;
                collect_overlap_box(self, h, read_vec2(argv[1]), read_vec2(argv[2]), filter, items);
                count = fill_collider_list(h, argv[5].as.obj, items);
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = count;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_point_one(void* ud, proscenia_script_host_t* h,
                                                           uint32_t argc,
                                                           const proscenia_value_t* argv,
                                                           proscenia_value_t* out_res,
                                                           proscenia_error_buf_t*) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || argc < 2) return PROSCENIA_SCRIPT_OK;
            UnityContactFilter2D storage{};
            const auto* filter = (argc >= 3) ? read_filter(argv[2], storage) : nullptr;
            std::vector<proscenia_vm_object_t> items;
            collect_overlap_circle(self, h, read_vec2(argv[1]), 0.0f, filter, items);
            if (!items.empty() && out_res) out_res->as.obj = items.front();
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_point_all(void* ud, proscenia_script_host_t* h,
                                                           uint32_t argc,
                                                           const proscenia_value_t* argv,
                                                           proscenia_value_t* out_res,
                                                           proscenia_error_buf_t* out_err) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            std::vector<proscenia_vm_object_t> items;
            if (self && argc >= 1) {
                UnityContactFilter2D f{};
                f.use_triggers = 1;
                f.use_layer_mask = 1;
                f.layer_mask = (argc >= 2) ? argv[1].as.i32 : -1;
                collect_overlap_circle(self, h, read_vec2(argv[0]), 0.0f, &f, items);
            }
            make_collider_array(self, h, items, out_res, out_err);
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_point_list(void* ud, proscenia_script_host_t* h,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t* out_res,
                                                            proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            int32_t count = 0;
            if (self && argc >= 4 && argv[3].kind == PROSCENIA_VAL_OBJECT) {
                UnityContactFilter2D storage{};
                const auto* filter = read_filter(argv[2], storage);
                std::vector<proscenia_vm_object_t> items;
                collect_overlap_circle(self, h, read_vec2(argv[1]), 0.0f, filter, items);
                count = fill_collider_list(h, argv[3].as.obj, items);
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = count;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_area_one(void* ud, proscenia_script_host_t* h,
                                                          uint32_t argc,
                                                          const proscenia_value_t* argv,
                                                          proscenia_value_t* out_res,
                                                          proscenia_error_buf_t*) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
            const Vec2 a = read_vec2(argv[1]);
            const Vec2 b = read_vec2(argv[2]);
            const Vec2 center{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
            const Vec2 size{std::fabs(b.x - a.x), std::fabs(b.y - a.y)};
            UnityContactFilter2D storage{};
            const auto* filter = (argc >= 4) ? read_filter(argv[3], storage) : nullptr;
            std::vector<proscenia_vm_object_t> items;
            collect_overlap_box(self, h, center, size, filter, items);
            if (!items.empty() && out_res) out_res->as.obj = items.front();
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t overlap_area_all(void* ud, proscenia_script_host_t* h,
                                                          uint32_t argc,
                                                          const proscenia_value_t* argv,
                                                          proscenia_value_t* out_res,
                                                          proscenia_error_buf_t* out_err) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            std::vector<proscenia_vm_object_t> items;
            if (self && argc >= 2) {
                const Vec2 a = read_vec2(argv[0]);
                const Vec2 b = read_vec2(argv[1]);
                const Vec2 center{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f};
                const Vec2 size{std::fabs(b.x - a.x), std::fabs(b.y - a.y)};
                UnityContactFilter2D f{};
                f.use_triggers = 1;
                f.use_layer_mask = 1;
                f.layer_mask = (argc >= 3) ? argv[2].as.i32 : -1;
                collect_overlap_box(self, h, center, size, &f, items);
            }
            make_collider_array(self, h, items, out_res, out_err);
            return PROSCENIA_SCRIPT_OK;
        }
        struct UnityRaycastHit2D {
            Vec2 centroid{0.0f, 0.0f};
            Vec2 point{0.0f, 0.0f};
            Vec2 normal{0.0f, 0.0f};
            float distance = 0.0f;
            float fraction = 0.0f;
            int32_t collider = 0;
        };
        static_assert(sizeof(UnityRaycastHit2D) == 36u, "Unity RaycastHit2D layout mismatch");
        static uint64_t make_col_pair_key(int32_t a, int32_t b) noexcept {
            const uint32_t ua = static_cast<uint32_t>(a);
            const uint32_t ub = static_cast<uint32_t>(b);
            return (ua < ub) ? ((static_cast<uint64_t>(ua) << 32u) | ub)
                             : ((static_cast<uint64_t>(ub) << 32u) | ua);
        }
        static proscenia_script_status_t get_layer_mask(void* ud, proscenia_script_host_t*,
                                                        uint32_t argc,
                                                        const proscenia_value_t* argv,
                                                        proscenia_value_t* out_res,
                                                        proscenia_error_buf_t*) {
            int32_t mask = -1;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32) {
                const int32_t layer = argv[0].as.i32;
                if (layer >= 0 && layer < 32) {
                    self->load_physics2d_settings();
                    mask = static_cast<int32_t>(
                        self->physics2d_layer_matrix_[static_cast<size_t>(layer)]);
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_I32;
                out_res->as.i32 = mask;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t ignore_layer_collision(void* ud, proscenia_script_host_t*,
                                                                uint32_t argc,
                                                                const proscenia_value_t* argv,
                                                                proscenia_value_t*,
                                                                proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_I32 &&
                argv[1].kind == PROSCENIA_VAL_I32) {
                const int32_t l1 = argv[0].as.i32;
                const int32_t l2 = argv[1].as.i32;
                const bool ignore =
                    (argc < 3) ||
                    (argv[2].kind == PROSCENIA_VAL_BOOL ? (argv[2].as.b != 0)
                                                        : (argv[2].as.i32 != 0));
                if (l1 >= 0 && l1 < 32 && l2 >= 0 && l2 < 32) {
                    self->load_physics2d_settings();
                    if (ignore) {
                        self->physics2d_layer_matrix_[static_cast<size_t>(l1)] &=
                            ~(1u << static_cast<uint32_t>(l2));
                        self->physics2d_layer_matrix_[static_cast<size_t>(l2)] &=
                            ~(1u << static_cast<uint32_t>(l1));
                    } else {
                        self->physics2d_layer_matrix_[static_cast<size_t>(l1)] |=
                            (1u << static_cast<uint32_t>(l2));
                        self->physics2d_layer_matrix_[static_cast<size_t>(l2)] |=
                            (1u << static_cast<uint32_t>(l1));
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t get_ignore_layer_collision(void* ud,
                                                                    proscenia_script_host_t*,
                                                                    uint32_t argc,
                                                                    const proscenia_value_t* argv,
                                                                    proscenia_value_t* out_res,
                                                                    proscenia_error_buf_t*) {
            bool ignored = false;
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2 && argv[0].kind == PROSCENIA_VAL_I32 &&
                argv[1].kind == PROSCENIA_VAL_I32) {
                const int32_t l1 = argv[0].as.i32;
                const int32_t l2 = argv[1].as.i32;
                if (l1 >= 0 && l1 < 32 && l2 >= 0 && l2 < 32) {
                    self->load_physics2d_settings();
                    ignored = ((self->physics2d_layer_matrix_[static_cast<size_t>(l1)] &
                                (1u << static_cast<uint32_t>(l2))) == 0u);
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = ignored ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t ignore_collision(void* ud, proscenia_script_host_t* h,
                                                          uint32_t argc,
                                                          const proscenia_value_t* argv,
                                                          proscenia_value_t*,
                                                          proscenia_error_buf_t*) {
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 2) {
                const auto* c1 = self->find_native(extract_native_ptr(h, argv[0]));
                const auto* c2 = self->find_native(extract_native_ptr(h, argv[1]));
                if (c1 && c2 && c1 != c2) {
                    const bool ignore =
                        (argc < 3) ||
                        (argv[2].kind == PROSCENIA_VAL_BOOL ? (argv[2].as.b != 0)
                                                            : (argv[2].as.i32 != 0));
                    const uint64_t key = make_col_pair_key(c1->instance_id, c2->instance_id);
                    if (ignore) {
                        self->ignored_collider_pairs_2d_.insert(key);
                    } else {
                        self->ignored_collider_pairs_2d_.erase(key);
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static bool ray_vs_circle(Vec2 ro, Vec2 rd, float max_d, Vec2 cc, float r, float& out_t,
                                  Vec2& out_n) noexcept {
            const float ox = ro.x - cc.x;
            const float oy = ro.y - cc.y;
            const float b = ox * rd.x + oy * rd.y;
            const float c = ox * ox + oy * oy - r * r;
            if (c <= 0.0f) {
                out_t = 0.0f;
                const float len = std::sqrt(ox * ox + oy * oy);
                out_n = (len > 1e-6f) ? Vec2{ox / len, oy / len} : Vec2{-rd.x, -rd.y};
                return true;
            }
            if (b > 0.0f) return false;
            const float disc = b * b - c;
            if (disc < 0.0f) return false;
            const float t = -b - std::sqrt(disc);
            if (t < 0.0f || t > max_d) return false;
            out_t = t;
            const float hx = ro.x + rd.x * t - cc.x;
            const float hy = ro.y + rd.y * t - cc.y;
            const float len = std::sqrt(hx * hx + hy * hy);
            out_n = (len > 1e-6f) ? Vec2{hx / len, hy / len} : Vec2{-rd.x, -rd.y};
            return true;
        }
        static bool ray_vs_aabb(Vec2 ro, Vec2 rd, float max_d, Vec2 cc, Vec2 half, float& out_t,
                                Vec2& out_n) noexcept {
            float tmin = 0.0f;
            float tmax = max_d;
            Vec2 n{0.0f, 0.0f};
            const float minx = cc.x - half.x, maxx = cc.x + half.x;
            const float miny = cc.y - half.y, maxy = cc.y + half.y;
            if (std::fabs(rd.x) < 1e-8f) {
                if (ro.x < minx || ro.x > maxx) return false;
            } else {
                const float inv = 1.0f / rd.x;
                float t1 = (minx - ro.x) * inv;
                float t2 = (maxx - ro.x) * inv;
                float nx = -1.0f;
                if (t1 > t2) {
                    std::swap(t1, t2);
                    nx = 1.0f;
                }
                if (t1 > tmin) {
                    tmin = t1;
                    n = Vec2{nx, 0.0f};
                }
                tmax = std::min(tmax, t2);
                if (tmin > tmax) return false;
            }
            if (std::fabs(rd.y) < 1e-8f) {
                if (ro.y < miny || ro.y > maxy) return false;
            } else {
                const float inv = 1.0f / rd.y;
                float t1 = (miny - ro.y) * inv;
                float t2 = (maxy - ro.y) * inv;
                float ny = -1.0f;
                if (t1 > t2) {
                    std::swap(t1, t2);
                    ny = 1.0f;
                }
                if (t1 > tmin) {
                    tmin = t1;
                    n = Vec2{0.0f, ny};
                }
                tmax = std::min(tmax, t2);
                if (tmin > tmax) return false;
            }
            if (tmin < 0.0f || tmin > max_d) return false;
            if (n.x == 0.0f && n.y == 0.0f) n = Vec2{-rd.x, -rd.y};
            out_t = tmin;
            out_n = n;
            return true;
        }
        static UnityRaycastHit2D sweep_cast(UnityObjectBridge* self, Vec2 origin, Vec2 dir,
                                            float max_dist, Vec2 expand_half, float expand_radius,
                                            const UnityContactFilter2D* filter) {
            UnityRaycastHit2D best{};
            if (!self || max_dist < 0.0f || !std::isfinite(origin.x) || !std::isfinite(origin.y)) {
                return best;
            }
            const float dlen = std::sqrt(dir.x * dir.x + dir.y * dir.y);
            if (dlen < 1e-7f) return best;
            const Vec2 nd{dir.x / dlen, dir.y / dlen};
            const float clamped_max = std::isfinite(max_dist) ? max_dist : 1e6f;
            float best_t = clamped_max;
            bool hit_any = false;
            for (const auto& up : self->objects_) {
                const NativeAssetObject* col = up.get();
                if (!col || col->destroyed || col->is_prefab_template || !col->enabled ||
                    !is_collider2d_cid(col->class_id) || col->class_id == 60 ||
                    col->class_id == 66 || !col->owner_go ||
                    !is_go_hierarchy_active(col->owner_go) || !is_collider_simulated(col)) {
                    continue;
                }
                if (!filter_allows(col, filter)) continue;
                Vec2 cc{}, ch{};
                float cr = 0.0f;
                bool is_circle = false;
                collider_world_geom(self, col, cc, ch, cr, is_circle);
                float t = 0.0f;
                Vec2 n{0.0f, 0.0f};
                bool hit = false;
                if (is_circle) {
                    const float eff_r = cr + expand_radius + std::max(expand_half.x, expand_half.y);
                    hit = ray_vs_circle(origin, nd, best_t, cc, eff_r, t, n);
                } else {
                    const Vec2 eff_h{ch.x + expand_half.x + expand_radius,
                                     ch.y + expand_half.y + expand_radius};
                    hit = ray_vs_aabb(origin, nd, best_t, cc, eff_h, t, n);
                }
                if (hit && (!hit_any || t < best_t)) {
                    hit_any = true;
                    best_t = t;
                    best.centroid = Vec2{origin.x + nd.x * t, origin.y + nd.y * t};
                    best.normal = n;
                    const float offset_r =
                        expand_radius > 0.0f ? expand_radius
                                             : (std::fabs(n.x) * expand_half.x +
                                                std::fabs(n.y) * expand_half.y);
                    best.point = Vec2{best.centroid.x - n.x * offset_r,
                                      best.centroid.y - n.y * offset_r};
                    best.distance = t;
                    best.fraction = (clamped_max > 1e-6f && std::isfinite(max_dist))
                                        ? (t / clamped_max)
                                        : 0.0f;
                    best.collider = col->instance_id;
                }
            }
            return best;
        }
        static proscenia_script_status_t write_hit_result(const UnityRaycastHit2D& hit,
                                                          uint32_t argc,
                                                          const proscenia_value_t* argv,
                                                          uint32_t out_idx,
                                                          proscenia_value_t* out_res) {
            if (out_idx != UINT32_MAX) {
                if (argc > out_idx && argv[out_idx].kind == PROSCENIA_VAL_PTR &&
                    argv[out_idx].as.ptr) {
                    std::memcpy(argv[out_idx].as.ptr, &hit, sizeof(UnityRaycastHit2D));
                }
                return PROSCENIA_SCRIPT_OK;
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BYTES;
                out_res->as.bytes.size = static_cast<uint32_t>(sizeof(UnityRaycastHit2D));
                std::memcpy(out_res->as.bytes.data, &hit, sizeof(UnityRaycastHit2D));
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t raycast_one(void* ud, proscenia_script_host_t*,
                                                     uint32_t argc, const proscenia_value_t* argv,
                                                     proscenia_value_t* out_res,
                                                     proscenia_error_buf_t*) {
            UnityRaycastHit2D hit{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 4) {
                UnityContactFilter2D storage{};
                const auto* filter = (argc >= 5) ? read_filter(argv[4], storage) : nullptr;
                hit = sweep_cast(self, read_vec2(argv[1]), read_vec2(argv[2]), argv[3].as.f32,
                                 Vec2{0.0f, 0.0f}, 0.0f, filter);
            }
            return write_hit_result(hit, argc, argv, UINT32_MAX, out_res);
        }
        static proscenia_script_status_t raycast_one_inj(void* ud, proscenia_script_host_t*,
                                                         uint32_t argc,
                                                         const proscenia_value_t* argv,
                                                         proscenia_value_t*,
                                                         proscenia_error_buf_t*) {
            UnityRaycastHit2D hit{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 6) {
                UnityContactFilter2D storage{};
                const auto* filter = read_filter(argv[4], storage);
                hit = sweep_cast(self, read_vec2(argv[1]), read_vec2(argv[2]), argv[3].as.f32,
                                 Vec2{0.0f, 0.0f}, 0.0f, filter);
            }
            return write_hit_result(hit, argc, argv, 5u, nullptr);
        }
        static proscenia_script_status_t circlecast_one(void* ud, proscenia_script_host_t*,
                                                        uint32_t argc,
                                                        const proscenia_value_t* argv,
                                                        proscenia_value_t* out_res,
                                                        proscenia_error_buf_t*) {
            UnityRaycastHit2D hit{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 5) {
                UnityContactFilter2D storage{};
                const auto* filter = (argc >= 6) ? read_filter(argv[5], storage) : nullptr;
                hit = sweep_cast(self, read_vec2(argv[1]), read_vec2(argv[3]), argv[4].as.f32,
                                 Vec2{0.0f, 0.0f}, std::max(0.0f, argv[2].as.f32), filter);
            }
            return write_hit_result(hit, argc, argv, UINT32_MAX, out_res);
        }
        static proscenia_script_status_t circlecast_one_inj(void* ud, proscenia_script_host_t*,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t*,
                                                            proscenia_error_buf_t*) {
            UnityRaycastHit2D hit{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 7) {
                UnityContactFilter2D storage{};
                const auto* filter = read_filter(argv[5], storage);
                hit = sweep_cast(self, read_vec2(argv[1]), read_vec2(argv[3]), argv[4].as.f32,
                                 Vec2{0.0f, 0.0f}, std::max(0.0f, argv[2].as.f32), filter);
            }
            return write_hit_result(hit, argc, argv, 6u, nullptr);
        }
        static proscenia_script_status_t boxcast_one(void* ud, proscenia_script_host_t*,
                                                     uint32_t argc, const proscenia_value_t* argv,
                                                     proscenia_value_t* out_res,
                                                     proscenia_error_buf_t*) {
            UnityRaycastHit2D hit{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 6) {
                const Vec2 sz = read_vec2(argv[2]);
                UnityContactFilter2D storage{};
                const auto* filter = (argc >= 7) ? read_filter(argv[6], storage) : nullptr;
                hit = sweep_cast(self, read_vec2(argv[1]), read_vec2(argv[4]), argv[5].as.f32,
                                 Vec2{std::fabs(sz.x) * 0.5f, std::fabs(sz.y) * 0.5f}, 0.0f,
                                 filter);
            }
            return write_hit_result(hit, argc, argv, UINT32_MAX, out_res);
        }
        static proscenia_script_status_t boxcast_one_inj(void* ud, proscenia_script_host_t*,
                                                         uint32_t argc,
                                                         const proscenia_value_t* argv,
                                                         proscenia_value_t*,
                                                         proscenia_error_buf_t*) {
            UnityRaycastHit2D hit{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 8) {
                const Vec2 sz = read_vec2(argv[2]);
                UnityContactFilter2D storage{};
                const auto* filter = read_filter(argv[6], storage);
                hit = sweep_cast(self, read_vec2(argv[1]), read_vec2(argv[4]), argv[5].as.f32,
                                 Vec2{std::fabs(sz.x) * 0.5f, std::fabs(sz.y) * 0.5f}, 0.0f,
                                 filter);
            }
            return write_hit_result(hit, argc, argv, 7u, nullptr);
        }
        static proscenia_script_status_t linecast_one(void* ud, proscenia_script_host_t*,
                                                      uint32_t argc, const proscenia_value_t* argv,
                                                      proscenia_value_t* out_res,
                                                      proscenia_error_buf_t*) {
            UnityRaycastHit2D hit{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 3) {
                const Vec2 s = read_vec2(argv[1]);
                const Vec2 e = read_vec2(argv[2]);
                const Vec2 d{e.x - s.x, e.y - s.y};
                const float len = std::sqrt(d.x * d.x + d.y * d.y);
                UnityContactFilter2D storage{};
                const auto* filter = (argc >= 4) ? read_filter(argv[3], storage) : nullptr;
                hit = sweep_cast(self, s, d, len, Vec2{0.0f, 0.0f}, 0.0f, filter);
            }
            return write_hit_result(hit, argc, argv, UINT32_MAX, out_res);
        }
        static proscenia_script_status_t linecast_one_inj(void* ud, proscenia_script_host_t*,
                                                          uint32_t argc,
                                                          const proscenia_value_t* argv,
                                                          proscenia_value_t*,
                                                          proscenia_error_buf_t*) {
            UnityRaycastHit2D hit{};
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && argc >= 5) {
                const Vec2 s = read_vec2(argv[1]);
                const Vec2 e = read_vec2(argv[2]);
                const Vec2 d{e.x - s.x, e.y - s.y};
                const float len = std::sqrt(d.x * d.x + d.y * d.y);
                UnityContactFilter2D storage{};
                const auto* filter = read_filter(argv[3], storage);
                hit = sweep_cast(self, s, d, len, Vec2{0.0f, 0.0f}, 0.0f, filter);
            }
            return write_hit_result(hit, argc, argv, 4u, nullptr);
        }
    };
    struct BoundsOps {
        struct UnityBounds {
            Vec3 center{0.0f, 0.0f, 0.0f};
            Vec3 extents{0.0f, 0.0f, 0.0f};
        };
        static Vec3 read_vec3(const proscenia_value_t& v) noexcept {
            Vec3 out{0.0f, 0.0f, 0.0f};
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                std::memcpy(&out, v.as.ptr, sizeof(Vec3));
            } else if (v.kind == PROSCENIA_VAL_VEC3) {
                out = {v.as.v3.x, v.as.v3.y, v.as.v3.z};
            }
            return out;
        }
        static const void* read_bounds_ptr(const proscenia_value_t& v) noexcept {
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) return v.as.ptr;
            if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                return reinterpret_cast<const void*>(static_cast<uintptr_t>(v.as.obj));
            }
            return nullptr;
        }
        static proscenia_script_status_t contains(void*, proscenia_script_host_t*, uint32_t argc,
                                                  const proscenia_value_t* argv,
                                                  proscenia_value_t* out_res,
                                                  proscenia_error_buf_t*) {
            bool inside = false;
            if (argc >= 2) {
                if (const void* bp = read_bounds_ptr(argv[0])) {
                    UnityBounds b{};
                    std::memcpy(&b, bp, sizeof(UnityBounds));
                    const Vec3 p = read_vec3(argv[1]);
                    inside = (std::fabs(p.x - b.center.x) <= b.extents.x + 1e-5f) &&
                             (std::fabs(p.y - b.center.y) <= b.extents.y + 1e-5f) &&
                             (std::fabs(p.z - b.center.z) <= b.extents.z + 1e-5f);
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = inside ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t sqr_distance(void*, proscenia_script_host_t*,
                                                      uint32_t argc, const proscenia_value_t* argv,
                                                      proscenia_value_t* out_res,
                                                      proscenia_error_buf_t*) {
            float d2 = 0.0f;
            if (argc >= 2) {
                if (const void* bp = read_bounds_ptr(argv[0])) {
                    UnityBounds b{};
                    std::memcpy(&b, bp, sizeof(UnityBounds));
                    const Vec3 p = read_vec3(argv[1]);
                    auto axis_d = [](float val, float c, float e) {
                        const float lo = c - e;
                        const float hi = c + e;
                        if (val < lo) return lo - val;
                        if (val > hi) return val - hi;
                        return 0.0f;
                    };
                    const float dx = axis_d(p.x, b.center.x, b.extents.x);
                    const float dy = axis_d(p.y, b.center.y, b.extents.y);
                    const float dz = axis_d(p.z, b.center.z, b.extents.z);
                    d2 = dx * dx + dy * dy + dz * dz;
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_F32;
                out_res->as.f32 = d2;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t closest_point(void*, proscenia_script_host_t*,
                                                       uint32_t argc, const proscenia_value_t* argv,
                                                       proscenia_value_t* out_res,
                                                       proscenia_error_buf_t*) {
            Vec3 cp{0.0f, 0.0f, 0.0f};
            if (argc >= 2) {
                if (const void* bp = read_bounds_ptr(argv[0])) {
                    UnityBounds b{};
                    std::memcpy(&b, bp, sizeof(UnityBounds));
                    const Vec3 p = read_vec3(argv[1]);
                    cp.x = std::clamp(p.x, b.center.x - b.extents.x, b.center.x + b.extents.x);
                    cp.y = std::clamp(p.y, b.center.y - b.extents.y, b.center.y + b.extents.y);
                    cp.z = std::clamp(p.z, b.center.z - b.extents.z, b.center.z + b.extents.z);
                }
            }
            if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                std::memcpy(argv[2].as.ptr, &cp, sizeof(Vec3));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_VEC3;
                out_res->as.v3 = {cp.x, cp.y, cp.z};
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t intersect_ray_aabb(void*, proscenia_script_host_t*,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t* out_res,
                                                            proscenia_error_buf_t*) {
            bool hit = false;
            float t_hit = 0.0f;
            if (argc >= 2 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
                argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                Vec3 ray[2]{};
                std::memcpy(ray, argv[0].as.ptr, sizeof(ray));
                UnityBounds b{};
                std::memcpy(&b, argv[1].as.ptr, sizeof(UnityBounds));
                float tmin = -1e30f;
                float tmax = 1e30f;
                const float orig[3] = {ray[0].x, ray[0].y, ray[0].z};
                const float dir[3] = {ray[1].x, ray[1].y, ray[1].z};
                const float ctr[3] = {b.center.x, b.center.y, b.center.z};
                const float ext[3] = {b.extents.x, b.extents.y, b.extents.z};
                bool ok = true;
                for (int i = 0; i < 3; ++i) {
                    const float lo = ctr[i] - ext[i];
                    const float hi = ctr[i] + ext[i];
                    if (std::fabs(dir[i]) < 1e-8f) {
                        if (orig[i] < lo || orig[i] > hi) {
                            ok = false;
                            break;
                        }
                    } else {
                        float t1 = (lo - orig[i]) / dir[i];
                        float t2 = (hi - orig[i]) / dir[i];
                        if (t1 > t2) std::swap(t1, t2);
                        tmin = std::max(tmin, t1);
                        tmax = std::min(tmax, t2);
                        if (tmin > tmax) {
                            ok = false;
                            break;
                        }
                    }
                }
                if (ok && tmax >= 0.0f) {
                    hit = true;
                    t_hit = (tmin >= 0.0f) ? tmin : tmax;
                }
            }
            if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                std::memcpy(argv[2].as.ptr, &t_hit, sizeof(float));
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_BOOL;
                out_res->as.b = hit ? 1 : 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    struct RandomHelper {
        static uint32_t& s0() noexcept { static uint32_t v = 0x6D2B79F5u; return v; }
        static uint32_t& s1() noexcept { static uint32_t v = 0x9E3779B9u; return v; }
        static uint32_t& s2() noexcept { static uint32_t v = 0x85EBCA6Bu; return v; }
        static uint32_t& s3() noexcept { static uint32_t v = 0xC2B2AE35u; return v; }
        static void seed(uint32_t sd) noexcept {
            s0() = sd ? sd : 0x6D2B79F5u;
            s1() = s0() * 1812433253u + 1u;
            s2() = s1() * 1812433253u + 1u;
            s3() = s2() * 1812433253u + 1u;
        }
        static uint32_t next_u32() noexcept {
            uint32_t t = s0();
            t ^= t << 11u;
            t ^= t >> 8u;
            s0() = s1();
            s1() = s2();
            s2() = s3();
            s3() = (s3() ^ (s3() >> 19u)) ^ t;
            return s3();
        }
        static float next_f01() noexcept {
            return static_cast<float>(next_u32() & 0x00FFFFFFu) / 16777216.0f;
        }
        static proscenia_script_status_t get_state(void*, proscenia_script_host_t*, uint32_t argc,
                                                   const proscenia_value_t* argv,
                                                   proscenia_value_t* out_res,
                                                   proscenia_error_buf_t*) {
            uint32_t st[4] = {s0(), s1(), s2(), s3()};
            if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(argv[0].as.ptr, st, sizeof(st));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_VEC4;
                std::memcpy(&out_res->as.v4, st, sizeof(st));
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t set_state(void*, proscenia_script_host_t*, uint32_t argc,
                                                   const proscenia_value_t* argv,
                                                   proscenia_value_t*, proscenia_error_buf_t*) {
            if (argc >= 1) {
                uint32_t st[4]{};
                if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                    std::memcpy(st, argv[0].as.ptr, sizeof(st));
                } else if (argv[0].kind == PROSCENIA_VAL_VEC4) {
                    std::memcpy(st, &argv[0].as.v4, sizeof(st));
                }
                if (st[0] || st[1] || st[2] || st[3]) {
                    s0() = st[0];
                    s1() = st[1];
                    s2() = st[2];
                    s3() = st[3];
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t inside_unit_circle(void*, proscenia_script_host_t*,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t* out_res,
                                                            proscenia_error_buf_t*) {
            const float angle = next_f01() * 6.283185307179586f;
            const float r = std::sqrt(next_f01());
            const Vec2 v{r * std::cos(angle), r * std::sin(angle)};
            if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(argv[0].as.ptr, &v, sizeof(Vec2));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_VEC2;
                out_res->as.v2 = {v.x, v.y};
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static Vec3 sample_on_unit_sphere() noexcept {
            const float z = next_f01() * 2.0f - 1.0f;
            const float phi = next_f01() * 6.283185307179586f;
            const float rxy = std::sqrt(std::max(0.0f, 1.0f - z * z));
            return Vec3{rxy * std::cos(phi), rxy * std::sin(phi), z};
        }
        static proscenia_script_status_t on_unit_sphere(void*, proscenia_script_host_t*,
                                                        uint32_t argc,
                                                        const proscenia_value_t* argv,
                                                        proscenia_value_t* out_res,
                                                        proscenia_error_buf_t*) {
            const Vec3 v = sample_on_unit_sphere();
            if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(argv[0].as.ptr, &v, sizeof(Vec3));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_VEC3;
                out_res->as.v3 = {v.x, v.y, v.z};
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t inside_unit_sphere(void*, proscenia_script_host_t*,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t* out_res,
                                                            proscenia_error_buf_t*) {
            const Vec3 dir = sample_on_unit_sphere();
            const float rad = std::cbrt(next_f01());
            const Vec3 v{dir.x * rad, dir.y * rad, dir.z * rad};
            if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(argv[0].as.ptr, &v, sizeof(Vec3));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_VEC3;
                out_res->as.v3 = {v.x, v.y, v.z};
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static proscenia_script_status_t rotation(void*, proscenia_script_host_t*, uint32_t argc,
                                                  const proscenia_value_t* argv,
                                                  proscenia_value_t* out_res,
                                                  proscenia_error_buf_t*) {
            const float u1 = next_f01();
            const float u2 = next_f01() * 6.283185307179586f;
            const float u3 = next_f01() * 6.283185307179586f;
            const float s1 = std::sqrt(std::max(0.0f, 1.0f - u1));
            const float s2 = std::sqrt(std::max(0.0f, u1));
            const Quat q{s1 * std::sin(u2), s1 * std::cos(u2), s2 * std::sin(u3),
                         s2 * std::cos(u3)};
            if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                std::memcpy(argv[0].as.ptr, &q, sizeof(Quat));
            } else if (out_res) {
                out_res->kind = PROSCENIA_VAL_QUAT;
                out_res->as.v4 = {q.x, q.y, q.z, q.w};
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    struct InstantiateSingleOps {
        static NativeAssetObject* extract_native(UnityObjectBridge* self,
                                                 proscenia_script_host_t* h,
                                                 const proscenia_value_t& v) noexcept {
            void* cached = (v.kind == PROSCENIA_VAL_PTR) ? v.as.ptr : nullptr;
            if (!cached && v.kind == PROSCENIA_VAL_OBJECT &&
                v.as.obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_field_ptr) {
                (void)h->vtable->get_field_ptr(h, v.as.obj, "m_CachedPtr", &cached);
            }
            return cached ? self->find_native_mut(cached) : nullptr;
        }
        static Vec3 read_vec3(const proscenia_value_t& v) noexcept {
            Vec3 out = Vec3::zero();
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                std::memcpy(&out, v.as.ptr, sizeof(Vec3));
            } else if (v.kind == PROSCENIA_VAL_VEC3) {
                out = Vec3{v.as.v3.x, v.as.v3.y, v.as.v3.z};
            }
            return out;
        }
        static Quat read_quat(const proscenia_value_t& v) noexcept {
            Quat out = Quat::identity();
            if (v.kind == PROSCENIA_VAL_PTR && v.as.ptr) {
                std::memcpy(&out, v.as.ptr, sizeof(Quat));
            } else if (v.kind == PROSCENIA_VAL_QUAT || v.kind == PROSCENIA_VAL_VEC4) {
                out = Quat{v.as.v4.x, v.as.v4.y, v.as.v4.z, v.as.v4.w};
            }
            return out;
        }
        static void apply_world_pose(UnityObjectBridge* self, NativeAssetObject* cloned,
                                     NativeAssetObject* p_tr, const Vec3& pos,
                                     const Quat& rot) noexcept {
            if (!cloned) return;
            auto* tr = (cloned->class_id == 4 || cloned->class_id == 224) ? cloned
                                                                          : cloned->transform;
            if (!tr && cloned->owner_go) tr = cloned->owner_go->transform;
            if (!tr) return;
            const Quat target_rot = TransformWorldOps::q_norm(rot);
            if (tr->class_id == 224) {
                Vec3 new_local = pos;
                if (!RectTransformHelper::is_root_screen_canvas(tr) && p_tr &&
                    p_tr->class_id == 224) {
                    TransformWorldOps::Mat4 p_l2w{};
                    Quat p_q = Quat::identity();
                    TransformWorldOps::compute_matrix(self, p_tr, p_l2w, p_q);
                    const TransformWorldOps::Mat4 p_w2l = TransformWorldOps::invert_affine(p_l2w);
                    double lx = 0.0, ly = 0.0, lz = 0.0;
                    p_w2l.transform_point(pos.x, pos.y, pos.z, lx, ly, lz);
                    new_local = Vec3{static_cast<float>(lx), static_cast<float>(ly),
                                     static_cast<float>(lz)};
                    tr->local_rotation = TransformWorldOps::q_norm(
                        TransformWorldOps::q_mul(TransformWorldOps::q_conj(p_q), target_rot));
                } else {
                    tr->local_rotation = target_rot;
                }
                const Vec2 aref = RectTransformHelper::calc_anchor_ref(self, tr);
                tr->local_position = new_local;
                tr->anchored_position.x = new_local.x - aref.x;
                tr->anchored_position.y = new_local.y - aref.y;
            } else if (p_tr) {
                TransformWorldOps::Mat4 p_l2w{};
                Quat p_q = Quat::identity();
                TransformWorldOps::compute_matrix(self, p_tr, p_l2w, p_q);
                const TransformWorldOps::Mat4 p_w2l = TransformWorldOps::invert_affine(p_l2w);
                double lx = 0.0, ly = 0.0, lz = 0.0;
                p_w2l.transform_point(pos.x, pos.y, pos.z, lx, ly, lz);
                tr->local_position = Vec3{static_cast<float>(lx), static_cast<float>(ly),
                                          static_cast<float>(lz)};
                tr->local_rotation = TransformWorldOps::q_norm(
                    TransformWorldOps::q_mul(TransformWorldOps::q_conj(p_q), target_rot));
            } else {
                tr->local_position = pos;
                tr->local_rotation = target_rot;
            }
        }
        static proscenia_script_status_t run(UnityObjectBridge* self, proscenia_script_host_t* h,
                                             uint32_t argc, const proscenia_value_t* argv,
                                             bool has_parent,
                                             proscenia_value_t* out_res) noexcept {
            const bool return_ptr = (argc >= 1 && argv[0].kind == PROSCENIA_VAL_PTR);
            if (out_res) {
                if (return_ptr) {
                    out_res->kind = PROSCENIA_VAL_PTR;
                    out_res->as.ptr = nullptr;
                } else {
                    out_res->kind = PROSCENIA_VAL_OBJECT;
                    out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
                }
            }
            if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
            auto* nat = extract_native(self, h, argv[0]);
            if (!nat) return PROSCENIA_SCRIPT_OK;

            NativeAssetObject* p_tr = nullptr;
            if (has_parent && argc >= 2) {
                if (auto* pn = extract_native(self, h, argv[1])) {
                    p_tr = (pn->class_id == 4 || pn->class_id == 224) ? pn : pn->transform;
                }
            }
            const uint32_t pos_idx = has_parent ? 2u : 1u;
            const uint32_t rot_idx = has_parent ? 3u : 2u;
            const bool has_pos = (pos_idx < argc);
            const bool has_rot = (rot_idx < argc);
            const Vec3 pos = has_pos ? read_vec3(argv[pos_idx]) : Vec3::zero();
            const Quat rot = has_rot ? read_quat(argv[rot_idx]) : Quat::identity();

            if (nat->class_id == 1 || nat->owner_go) {
                char cbuf[256] = {};
                proscenia_error_buf_t cerr{cbuf, sizeof(cbuf)};
                nat = self->clone_hierarchy(h, nat, p_tr, &cerr, false);
            } else {
                mark_hierarchy_prefab(nat, false);
                auto* tr = (nat->class_id == 4 || nat->class_id == 224) ? nat : nat->transform;
                if (!tr && nat->owner_go) tr = nat->owner_go->transform;
                if (tr && p_tr && tr != p_tr && !tr->parent) {
                    tr->parent = p_tr;
                    p_tr->children.push_back(tr);
                }
            }
            if (nat && (has_pos || has_rot)) {
                auto* cur_tr = (nat->class_id == 4 || nat->class_id == 224) ? nat : nat->transform;
                if (!cur_tr && nat->owner_go) cur_tr = nat->owner_go->transform;
                NativeAssetObject* eff_parent = cur_tr ? cur_tr->parent : p_tr;
                const Vec3 eff_pos = has_pos ? pos : (cur_tr ? cur_tr->local_position : Vec3::zero());
                const Quat eff_rot =
                    has_rot ? rot : (cur_tr ? cur_tr->local_rotation : Quat::identity());
                apply_world_pose(self, nat, eff_parent, eff_pos, eff_rot);
            }
            if (nat) {
                self->awaken_hierarchy_immediate(h, nat);
            }
            if (nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL && out_res) {
                if (return_ptr) {
                    if (h->vtable->get_gc_handle_intptr) {
                        void* gc_ptr = nullptr;
                        if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &gc_ptr) ==
                            PROSCENIA_SCRIPT_OK) {
                            out_res->as.ptr = gc_ptr;
                        }
                    }
                } else if (h->vtable->resolve_handle) {
                    proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, nat->gc_handle, &obj) == PROSCENIA_SCRIPT_OK) {
                        out_res->as.obj = obj;
                    }
                }
            }
            return PROSCENIA_SCRIPT_OK;
        }
    };
    auto obj_instantiate_single = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        return InstantiateSingleOps::run(static_cast<UnityObjectBridge*>(ud), h, argc, argv, false,
                                         out_res);
    };
    auto obj_instantiate_single_with_parent =
        [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
        return InstantiateSingleOps::run(static_cast<UnityObjectBridge*>(ud), h, argc, argv, true,
                                         out_res);
    };
    const struct { const char* sig; proscenia_icall_fn fn; } bindings[] = {
        {"UnityEngine.Object::GetOffsetOfInstanceIDInCPlusPlusObject", obj_offset},
        {"UnityEngine.Object::CurrentThreadIsMainThread", obj_main_thread},
        {"UnityEngine.Object::GetName", &UnityObjectBridge::icall_obj_get_name_str},
        {"UnityEngine.Object::GetName_Injected", &UnityObjectBridge::icall_obj_get_name},
        {"UnityEngine.Object::SetName", obj_set_name},
        {"UnityEngine.Object::SetName_Injected", obj_set_name},
        {"UnityEngine.Object::set_hideFlags_Injected", tr_noop},
        {"UnityEngine.Object::get_hideFlags_Injected", cam_zero_i32},
        {"UnityEngine.Object::Internal_CloneSingle", obj_clone_single_parent},
        {"UnityEngine.Object::Internal_CloneSingle_Injected", obj_clone_single},
        {"UnityEngine.Object::Internal_CloneSingleWithParent", obj_clone_single_parent},
        {"UnityEngine.Object::Internal_CloneSingleWithParent_Injected",
         obj_clone_single_parent_inj},
        {"UnityEngine.Object::Internal_InstantiateSingle", obj_instantiate_single},
        {"UnityEngine.Object::Internal_InstantiateSingle_Injected", obj_instantiate_single},
        {"UnityEngine.Object::Internal_InstantiateSingleWithParent",
         obj_instantiate_single_with_parent},
        {"UnityEngine.Object::Internal_InstantiateSingleWithParent_Injected",
         obj_instantiate_single_with_parent},
        {"UnityEngine.SystemInfo::get_operatingSystemFamily", sysinfo_os_family},
        {"UnityEngine.SystemInfo::GetOperatingSystemFamily", sysinfo_os_family},
        {"UnityEngine.SystemInfo::GetProcessorCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 8; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.SystemInfo::GetDeviceType",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 3; } // Desktop
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.SystemInfo::GetMaxRenderTextureSize",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 8192; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.SystemInfo::GetGraphicsUVStartsAtTop", rt_true},
        {"UnityEngine.SystemInfo::SupportsTextureFormatNative", rt_true},
        {"UnityEngine.SystemInfo::HasRenderTextureNative", rt_true},
        {"UnityEngine.SystemInfo::SupportedRenderTargetCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 4; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.MonoBehaviour::IsObjectMonoBehaviour", rt_true},
        {"UnityEngine.MonoBehaviour::IsObjectMonoBehaviour_Injected", rt_true},
        {"UnityEngine.MonoBehaviour::StartCoroutineManaged", mb_start_coroutine_by_name},
        {"UnityEngine.MonoBehaviour::StartCoroutineManaged_Injected", mb_start_coroutine_by_name},
        {"UnityEngine.MonoBehaviour::StartCoroutineManaged2", mb_start_coroutine},
        {"UnityEngine.MonoBehaviour::StartCoroutineManaged2_Injected", mb_start_coroutine},
        {"UnityEngine.MonoBehaviour::StopCoroutine", mb_stop_coroutine_by_name},
        {"UnityEngine.MonoBehaviour::StopCoroutine_Injected", mb_stop_coroutine_by_name},
        {"UnityEngine.MonoBehaviour::StopCoroutineManaged", mb_stop_coroutine_obj},
        {"UnityEngine.MonoBehaviour::StopCoroutineManaged_Injected", mb_stop_coroutine_obj},
        {"UnityEngine.MonoBehaviour::StopCoroutineFromEnumeratorManaged", mb_stop_coroutine_obj},
        {"UnityEngine.MonoBehaviour::StopCoroutineFromEnumeratorManaged_Injected",
         mb_stop_coroutine_obj},
        {"UnityEngine.MonoBehaviour::StopAllCoroutines", mb_stop_all_coroutines},
        {"UnityEngine.MonoBehaviour::StopAllCoroutines_Injected", mb_stop_all_coroutines},
        {"UnityEngine.Coroutine::ReleaseCoroutine", tr_noop},
        {"UnityEngine.Coroutine::Internal_ReleaseCoroutine", tr_noop},
        {"UnityEngine.Object::DontDestroyOnLoad", obj_dont_destroy_on_load},
        {"UnityEngine.Object::DontDestroyOnLoad_Injected", obj_dont_destroy_on_load},
        {"UnityEngine.Object::Internal_InstantiateAsyncWithParams_Injected", obj_instantiate_async},
        {"UnityEngine.AsyncOperation::get_isDone", async_op_is_done},
        {"UnityEngine.AsyncOperation::get_isDone_Injected", async_op_is_done},
        {"UnityEngine.AsyncOperation::get_progress", async_op_progress},
        {"UnityEngine.AsyncOperation::get_progress_Injected", async_op_progress},
        {"UnityEngine.AsyncOperation::get_allowSceneActivation", async_op_get_allow_act},
        {"UnityEngine.AsyncOperation::get_allowSceneActivation_Injected", async_op_get_allow_act},
        {"UnityEngine.AsyncOperation::set_allowSceneActivation", async_op_set_allow_act},
        {"UnityEngine.AsyncOperation::set_allowSceneActivation_Injected", async_op_set_allow_act},
        {"UnityEngine.AsyncOperation::get_priority", async_op_get_priority},
        {"UnityEngine.AsyncOperation::get_priority_Injected", async_op_get_priority},
        {"UnityEngine.AsyncOperation::set_priority", async_op_set_priority},
        {"UnityEngine.AsyncOperation::set_priority_Injected", async_op_set_priority},
        {"UnityEngine.AsyncOperation::InternalSetManagedObject", async_op_set_managed},
        {"UnityEngine.AsyncOperation::InternalDestroy", async_op_destroy},
        {"UnityEngine.SceneManagement.SceneManagerAPIInternal::LoadSceneAsyncNameIndexInternal",
         sm_load_async},
        {"UnityEngine.SceneManagement.SceneManagerAPIInternal::LoadSceneAsyncNameIndexInternal_Injected",
         sm_load_async},
        {"UnityEngine.SceneManagement.SceneManager::LoadSceneAsyncNameIndexInternal",
         sm_load_async},
        {"UnityEngine.SceneManagement.SceneManager::LoadSceneAsyncNameIndexInternal_Injected",
         sm_load_async},
        {"UnityEngine.SceneManagement.SceneManagerAPIInternal::UnloadSceneNameIndexInternal",
         sm_unload_async},
        {"UnityEngine.SceneManagement.SceneManagerAPIInternal::UnloadSceneNameIndexInternal_Injected",
         sm_unload_async},
        {"UnityEngine.SceneManagement.SceneManagerAPIInternal::GetNumScenesInBuildSettings",
         sm_get_num_in_build},
        {"UnityEngine.SceneManagement.SceneManager::get_sceneCount", sm_get_scene_count},
        {"UnityEngine.SceneManagement.SceneManager::get_sceneCountInBuildSettings",
         sm_get_num_in_build},
        {"UnityEngine.SceneManagement.SceneManager::GetActiveScene", sm_get_active},
        {"UnityEngine.SceneManagement.SceneManager::GetActiveScene_Injected", sm_get_active},
        {"UnityEngine.SceneManagement.SceneManager::SetActiveScene", sm_set_active},
        {"UnityEngine.SceneManagement.SceneManager::SetActiveScene_Injected", sm_set_active},
        {"UnityEngine.SceneManagement.SceneManager::GetSceneAt", sm_get_scene_at},
        {"UnityEngine.SceneManagement.SceneManager::GetSceneAt_Injected", sm_get_scene_at},
        {"UnityEngine.SceneManagement.SceneManager::GetSceneByName", sm_get_scene_by_name},
        {"UnityEngine.SceneManagement.SceneManager::GetSceneByName_Injected",
         sm_get_scene_by_name},
        {"UnityEngine.SceneManagement.SceneManager::GetSceneByPath", sm_get_scene_by_name},
        {"UnityEngine.SceneManagement.SceneManager::GetSceneByPath_Injected",
         sm_get_scene_by_name},
        {"UnityEngine.SceneManagement.SceneManager::GetSceneByBuildIndex",
         sm_get_scene_by_build_idx},
        {"UnityEngine.SceneManagement.SceneManager::GetSceneByBuildIndex_Injected",
         sm_get_scene_by_build_idx},
        {"UnityEngine.SceneManagement.SceneManager::MoveGameObjectToScene", sm_move_go_to_scene},
        {"UnityEngine.SceneManagement.SceneManager::MoveGameObjectToScene_Injected",
         sm_move_go_to_scene},
        {"UnityEngine.SceneManagement.Scene::IsValidInternal", scene_is_valid},
        {"UnityEngine.SceneManagement.Scene::GetNameInternal", scene_get_name},
        {"UnityEngine.SceneManagement.Scene::GetNameInternal_Injected", scene_get_name},
        {"UnityEngine.SceneManagement.Scene::GetPathInternal", scene_get_path},
        {"UnityEngine.SceneManagement.Scene::GetPathInternal_Injected", scene_get_path},
        {"UnityEngine.SceneManagement.Scene::GetBuildIndexInternal", scene_get_build_index},
        {"UnityEngine.SceneManagement.Scene::GetIsLoadedInternal", scene_get_is_loaded},
        {"UnityEngine.SceneManagement.Scene::GetIsDirtyInternal", rt_false},
        {"UnityEngine.SceneManagement.Scene::GetRootCountInternal", scene_get_root_count},
        {"UnityEngine.SceneManagement.Scene::GetRootGameObjectsInternal", scene_get_root_gos},
        {"UnityEngine.SceneManagement.SceneUtility::GetScenePathByBuildIndex",
         su_get_path_by_index},
        {"UnityEngine.SceneManagement.SceneUtility::GetScenePathByBuildIndex_Injected",
         su_get_path_by_index},
        {"UnityEngine.SceneManagement.SceneUtility::GetBuildIndexByScenePath",
         su_get_index_by_path},
        {"UnityEngine.SceneManagement.SceneUtility::GetBuildIndexByScenePath_Injected",
         su_get_index_by_path},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::CreateMarker",
         profiler_create_marker},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::CreateMarker_Injected",
         profiler_create_marker},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::BeginSample", tr_noop},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerUnsafeUtility::EndSample", tr_noop},
        {"Unity.Profiling.ProfilerRecorder::Create_Injected", profiler_recorder_create},
        {"Unity.Profiling.ProfilerRecorder::Control_Injected", tr_noop},
        {"Unity.Profiling.ProfilerRecorder::GetValid_Injected", rt_true},
        {"Unity.Profiling.ProfilerRecorder::GetRunning_Injected", app_get_is_editor},
        {"Unity.Profiling.ProfilerRecorder::GetWrapped_Injected", app_get_is_editor},
        {"Unity.Profiling.ProfilerRecorder::GetCount_Injected", cam_zero_i32},
        {"Unity.Profiling.ProfilerRecorder::GetValueUnitType_Injected", cam_zero_i32},
        {"Unity.Profiling.ProfilerRecorder::GetValueDataType_Injected", cam_zero_i32},
        {"Unity.Profiling.ProfilerRecorder::GetCurrentValue_Injected", cam_zero_i64},
        {"Unity.Profiling.ProfilerRecorder::GetLastValue_Injected", cam_zero_i64},
        {"Unity.Profiling.ProfilerRecorder::GetCurrentValueAsDouble_Injected", input_zero_f64},
        {"Unity.Profiling.ProfilerRecorder::GetLastValueAsDouble_Injected", input_zero_f64},
        {"Unity.Profiling.ProfilerRecorder::GetSampleInternal_Injected", tr_noop},
        {"Unity.Profiling.ProfilerRecorder::CopyTo_List_Injected", cam_zero_i32},
        {"Unity.Profiling.ProfilerRecorder::CopyTo_Pointer_Injected", cam_zero_i32},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerRecorderHandle::GetDescriptionInternal_Injected",
         tr_noop},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerRecorderHandle::GetByName__Unmanaged",
         tr_noop},
        {"Unity.Profiling.LowLevel.Unsafe.ProfilerRecorderHandle::GetAvailable_Injected",
         tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::set_hasDeviceDiscoveredCallback",
         nis_set_has_dev_cb},
        {"UnityEngineInternal.Input.NativeInputSystem::get_currentTime", nis_get_current_time},
        {"UnityEngineInternal.Input.NativeInputSystem::get_currentTimeOffsetToRealtimeSinceStartup",
         input_zero_f64},
        {"UnityEngineInternal.Input.NativeInputSystem::SetPollingFrequency", tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::GetPollingFrequency", input_poll_freq},
        {"UnityEngineInternal.Input.NativeInputSystem::AllocateDeviceId", input_alloc_id},
        {"UnityEngineInternal.Input.NativeInputSystem::IOCTL", input_ioctl},
        {"UnityEngineInternal.Input.NativeInputSystem::QueueInputEvent", tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::Update", nis_update},
        {"UnityEngineInternal.Input.NativeInputSystem::get_normalizeScrollWheelDelta",
         app_get_is_playing},
        {"UnityEngineInternal.Input.NativeInputSystem::set_normalizeScrollWheelDelta", tr_noop},
        {"UnityEngineInternal.Input.NativeInputSystem::get_scrollWheelDeltaPerTick", input_f32_one},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Malloc", unsafe_malloc},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MallocTracked", unsafe_malloc},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::Free", unsafe_free},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::FreeTracked", unsafe_free},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemClear", unsafe_memclear},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCpy", unsafe_memcpy},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemMove", unsafe_memmove},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCmp", unsafe_memcmp},
        {"Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemSet", unsafe_memset},
        {"UnityEngine.GameObject::Internal_CreateGameObject", go_internal_create},
        {"UnityEngine.GameObject::Internal_CreateGameObject_Injected", go_internal_create},
        {"UnityEngine.GameObject::get_scene", go_get_scene},
        {"UnityEngine.GameObject::get_scene_Injected", go_get_scene},
        {"UnityEngine.Application::IsPlaying", rt_true},
        {"UnityEngine.Application::IsPlaying_Injected", rt_true},
        {"UnityEngine.GameObject::Internal_AddComponentWithType", go_add_component},
        {"UnityEngine.GameObject::Internal_AddComponentWithType_Injected", go_add_component},
        {"UnityEngine.GameObject::get_transform", go_get_transform},
        {"UnityEngine.GameObject::get_transform_Injected", go_get_transform_inj},
        {"UnityEngine.GameObject::SetActive", go_set_active},
        {"UnityEngine.GameObject::SetActive_Injected", go_set_active},
        {"UnityEngine.GameObject::Find", go_find},
        {"UnityEngine.GameObject::Find_Injected", go_find_inj},
        {"UnityEngine.GameObject::FindGameObjectWithTag",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_OBJECT;
                 out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || argc < 1 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
             const std::string q = (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW)
                                       ? std::string(argv[0].as.utf8.data ? argv[0].as.utf8.data
                                                                          : "",
                                                     argv[0].as.utf8.length)
                                       : (argv[0].kind == PROSCENIA_VAL_PTR
                                              ? uwr_read_span_or_str(argv[0])
                                              : read_managed_string_utf8(h, argv[0].as.obj, 256u));
             if (q.empty()) return PROSCENIA_SCRIPT_OK;
             for (const auto& obj : self->objects_) {
                 if (!obj || obj->destroyed || obj->is_prefab_template || obj->class_id != 1) {
                     continue;
                 }
                 if (obj->tag_name == q && is_go_hierarchy_active(obj.get()) &&
                     obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                     proscenia_vm_object_t go_obj = PROSCENIA_VM_HANDLE_NULL;
                     if (h->vtable->resolve_handle(h, obj->gc_handle, &go_obj) ==
                             PROSCENIA_SCRIPT_OK &&
                         out_res) {
                         out_res->as.obj = go_obj;
                         return PROSCENIA_SCRIPT_OK;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.GameObject::FindGameObjectWithTag_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_PTR;
                 out_res->as.ptr = nullptr;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || argc < 1 || !h->vtable->get_gc_handle_intptr) {
                 return PROSCENIA_SCRIPT_OK;
             }
             const std::string q = (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW)
                                       ? std::string(argv[0].as.utf8.data ? argv[0].as.utf8.data
                                                                          : "",
                                                     argv[0].as.utf8.length)
                                       : (argv[0].kind == PROSCENIA_VAL_PTR
                                              ? uwr_read_span_or_str(argv[0])
                                              : read_managed_string_utf8(h, argv[0].as.obj, 256u));
             if (q.empty()) return PROSCENIA_SCRIPT_OK;
             for (const auto& obj : self->objects_) {
                 if (!obj || obj->destroyed || obj->is_prefab_template || obj->class_id != 1) {
                     continue;
                 }
                 if (obj->tag_name == q && is_go_hierarchy_active(obj.get()) &&
                     obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                     void* gc_ptr = nullptr;
                     if (h->vtable->get_gc_handle_intptr(h, obj->gc_handle, &gc_ptr) ==
                             PROSCENIA_SCRIPT_OK &&
                         out_res) {
                         out_res->as.ptr = gc_ptr;
                         return PROSCENIA_SCRIPT_OK;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.GameObject::FindWithTag",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_OBJECT;
                 out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || argc < 1 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
             const std::string q = (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW)
                                       ? std::string(argv[0].as.utf8.data ? argv[0].as.utf8.data
                                                                          : "",
                                                     argv[0].as.utf8.length)
                                       : (argv[0].kind == PROSCENIA_VAL_PTR
                                              ? uwr_read_span_or_str(argv[0])
                                              : read_managed_string_utf8(h, argv[0].as.obj, 256u));
             if (q.empty()) return PROSCENIA_SCRIPT_OK;
             for (const auto& obj : self->objects_) {
                 if (!obj || obj->destroyed || obj->is_prefab_template || obj->class_id != 1) {
                     continue;
                 }
                 if (obj->tag_name == q && is_go_hierarchy_active(obj.get()) &&
                     obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                     proscenia_vm_object_t go_obj = PROSCENIA_VM_HANDLE_NULL;
                     if (h->vtable->resolve_handle(h, obj->gc_handle, &go_obj) ==
                             PROSCENIA_SCRIPT_OK &&
                         out_res) {
                         out_res->as.obj = go_obj;
                         return PROSCENIA_SCRIPT_OK;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.GameObject::FindWithTag_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_PTR;
                 out_res->as.ptr = nullptr;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || argc < 1 || !h->vtable->get_gc_handle_intptr) {
                 return PROSCENIA_SCRIPT_OK;
             }
             const std::string q = (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW)
                                       ? std::string(argv[0].as.utf8.data ? argv[0].as.utf8.data
                                                                          : "",
                                                     argv[0].as.utf8.length)
                                       : (argv[0].kind == PROSCENIA_VAL_PTR
                                              ? uwr_read_span_or_str(argv[0])
                                              : read_managed_string_utf8(h, argv[0].as.obj, 256u));
             if (q.empty()) return PROSCENIA_SCRIPT_OK;
             for (const auto& obj : self->objects_) {
                 if (!obj || obj->destroyed || obj->is_prefab_template || obj->class_id != 1) {
                     continue;
                 }
                 if (obj->tag_name == q && is_go_hierarchy_active(obj.get()) &&
                     obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                     void* gc_ptr = nullptr;
                     if (h->vtable->get_gc_handle_intptr(h, obj->gc_handle, &gc_ptr) ==
                             PROSCENIA_SCRIPT_OK &&
                         out_res) {
                         out_res->as.ptr = gc_ptr;
                         return PROSCENIA_SCRIPT_OK;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.GameObject::FindGameObjectsWithTag",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_OBJECT;
                 out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || argc < 1 || !h->vtable->resolve_handle ||
                 !h->vtable->create_object_array) {
                 return PROSCENIA_SCRIPT_OK;
             }
             const std::string q = (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW)
                                       ? std::string(argv[0].as.utf8.data ? argv[0].as.utf8.data
                                                                          : "",
                                                     argv[0].as.utf8.length)
                                       : (argv[0].kind == PROSCENIA_VAL_PTR
                                              ? uwr_read_span_or_str(argv[0])
                                              : read_managed_string_utf8(h, argv[0].as.obj, 256u));
             std::vector<proscenia_vm_object_t> items;
             if (!q.empty()) {
                 for (const auto& obj : self->objects_) {
                     if (!obj || obj->destroyed || obj->is_prefab_template || obj->class_id != 1) {
                         continue;
                     }
                     if (obj->tag_name == q && is_go_hierarchy_active(obj.get()) &&
                         obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                         proscenia_vm_object_t go_obj = PROSCENIA_VM_HANDLE_NULL;
                         if (h->vtable->resolve_handle(h, obj->gc_handle, &go_obj) ==
                                 PROSCENIA_SCRIPT_OK &&
                             go_obj != PROSCENIA_VM_HANDLE_NULL) {
                             items.push_back(go_obj);
                         }
                     }
                 }
             }
             if (self->cls_game_object_ != PROSCENIA_VM_HANDLE_NULL && out_res) {
                 proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                 if (h->vtable->create_object_array(h, self->cls_game_object_,
                                                    items.empty() ? nullptr : items.data(),
                                                    items.size(), &arr, out_err) ==
                     PROSCENIA_SCRIPT_OK) {
                     out_res->as.obj = arr;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.GameObject::FindGameObjectsWithTag_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_OBJECT;
                 out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || argc < 1 || !h->vtable->resolve_handle ||
                 !h->vtable->create_object_array) {
                 return PROSCENIA_SCRIPT_OK;
             }
             const std::string q = (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW)
                                       ? std::string(argv[0].as.utf8.data ? argv[0].as.utf8.data
                                                                          : "",
                                                     argv[0].as.utf8.length)
                                       : (argv[0].kind == PROSCENIA_VAL_PTR
                                              ? uwr_read_span_or_str(argv[0])
                                              : read_managed_string_utf8(h, argv[0].as.obj, 256u));
             std::vector<proscenia_vm_object_t> items;
             if (!q.empty()) {
                 for (const auto& obj : self->objects_) {
                     if (!obj || obj->destroyed || obj->is_prefab_template || obj->class_id != 1) {
                         continue;
                     }
                     if (obj->tag_name == q && is_go_hierarchy_active(obj.get()) &&
                         obj->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                         proscenia_vm_object_t go_obj = PROSCENIA_VM_HANDLE_NULL;
                         if (h->vtable->resolve_handle(h, obj->gc_handle, &go_obj) ==
                                 PROSCENIA_SCRIPT_OK &&
                             go_obj != PROSCENIA_VM_HANDLE_NULL) {
                             items.push_back(go_obj);
                         }
                     }
                 }
             }
             if (self->cls_game_object_ != PROSCENIA_VM_HANDLE_NULL && out_res) {
                 proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
                 if (h->vtable->create_object_array(h, self->cls_game_object_,
                                                    items.empty() ? nullptr : items.data(),
                                                    items.size(), &arr, out_err) ==
                     PROSCENIA_SCRIPT_OK) {
                     out_res->as.obj = arr;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.GameObject::SendMessage", go_send_message},
        {"UnityEngine.GameObject::SendMessage_Injected", go_send_message},
        {"UnityEngine.GameObject::get_activeSelf", go_get_active},
        {"UnityEngine.GameObject::get_activeSelf_Injected", go_get_active},
        {"UnityEngine.GameObject::get_activeInHierarchy", go_get_active},
        {"UnityEngine.GameObject::get_activeInHierarchy_Injected", go_get_active},
        {"UnityEngine.GameObject::set_layer", go_set_layer},
        {"UnityEngine.GameObject::set_layer_Injected", go_set_layer},
        {"UnityEngine.GameObject::get_layer", go_get_layer},
        {"UnityEngine.GameObject::get_layer_Injected", go_get_layer},
        {"UnityEngine.GameObject::set_tag", go_set_tag},
        {"UnityEngine.GameObject::set_tag_Injected", go_set_tag},
        {"UnityEngine.GameObject::get_tag", go_get_tag_str},
        {"UnityEngine.GameObject::get_tag_Injected", go_get_tag},
        {"UnityEngine.GameObject::CompareTag", go_compare_tag},
        {"UnityEngine.GameObject::CompareTag_Injected", go_compare_tag},
        {"UnityEngine.GameObject::CompareTag_Internal", go_compare_tag},
        {"UnityEngine.GameObject::CompareTag_Internal_Injected", go_compare_tag},
        {"UnityEngine.Component::set_tag", go_set_tag},
        {"UnityEngine.Component::set_tag_Injected", go_set_tag},
        {"UnityEngine.Component::get_tag", go_get_tag_str},
        {"UnityEngine.Component::get_tag_Injected", go_get_tag},
        {"UnityEngine.Component::CompareTag", go_compare_tag},
        {"UnityEngine.Component::CompareTag_Injected", go_compare_tag},
        {"UnityEngine.Component::CompareTag_Internal", go_compare_tag},
        {"UnityEngine.Component::CompareTag_Internal_Injected", go_compare_tag},
        {"UnityEngine.Behaviour::set_enabled", beh_set_enabled},
        {"UnityEngine.Behaviour::set_enabled_Injected", beh_set_enabled},
        {"UnityEngine.Behaviour::get_enabled", beh_get_enabled},
        {"UnityEngine.Behaviour::get_enabled_Injected", beh_get_enabled},
        {"UnityEngine.Behaviour::get_isActiveAndEnabled", beh_is_active_enabled},
        {"UnityEngine.Behaviour::get_isActiveAndEnabled_Injected", beh_is_active_enabled},
        {"UnityEngine.Object::MarkDirty", tr_noop},
        {"UnityEngine.Object::MarkDirty_Injected", tr_noop},
        {"UnityEngine.UISystemProfilerApi::BeginSample", tr_noop},
        {"UnityEngine.UISystemProfilerApi::EndSample", tr_noop},
        {"UnityEngine.UISystemProfilerApi::AddMarker", tr_noop},
        {"UnityEngine.UISystemProfilerApi::AddMarker_Injected", tr_noop},
        {"UnityEngine.Screen::SetResolution", screen_set_res},
        {"UnityEngine.Screen::SetResolution_Injected", screen_set_res},
        {"UnityEngine.PlayerPrefs::HasKey", prefs_has_key},
        {"UnityEngine.PlayerPrefs::HasKey_Injected", prefs_has_key},
        {"UnityEngine.PlayerPrefs::TrySetInt", prefs_set_int},
        {"UnityEngine.PlayerPrefs::TrySetInt_Injected", prefs_set_int},
        {"UnityEngine.PlayerPrefs::GetInt", prefs_get_int},
        {"UnityEngine.PlayerPrefs::GetInt_Injected", prefs_get_int},
        {"UnityEngine.PlayerPrefs::TrySetFloat", prefs_set_float},
        {"UnityEngine.PlayerPrefs::TrySetFloat_Injected", prefs_set_float},
        {"UnityEngine.PlayerPrefs::GetFloat", prefs_get_float},
        {"UnityEngine.PlayerPrefs::GetFloat_Injected", prefs_get_float},
        {"UnityEngine.PlayerPrefs::TrySetSetString", prefs_set_string},
        {"UnityEngine.PlayerPrefs::TrySetSetString_Injected", prefs_set_string},
        {"UnityEngine.PlayerPrefs::TrySetString", prefs_set_string},
        {"UnityEngine.PlayerPrefs::TrySetString_Injected", prefs_set_string},
        {"UnityEngine.PlayerPrefs::GetString", prefs_get_string},
        {"UnityEngine.PlayerPrefs::GetString_Injected", prefs_get_string},
        {"UnityEngine.PlayerPrefs::DeleteKey", prefs_delete_key},
        {"UnityEngine.PlayerPrefs::DeleteKey_Injected", prefs_delete_key},
        {"UnityEngine.PlayerPrefs::DeleteAll", prefs_delete_all},
        {"UnityEngine.PlayerPrefs::Save", tr_noop},
        {"UnityEngine.Profiling.Profiler::get_usedHeapSize", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::get_usedHeapSizeLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetMonoUsedSize", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetMonoUsedSizeLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetMonoHeapSize", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetMonoHeapSizeLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetTotalAllocatedMemory", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetTotalAllocatedMemoryLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetTotalReservedMemory", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetTotalReservedMemoryLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetTotalUnusedReservedMemory", cam_zero_i32},
        {"UnityEngine.Profiling.Profiler::GetTotalUnusedReservedMemoryLong", zero_i64},
        {"UnityEngine.Profiling.Profiler::GetAllocatedMemoryForGraphicsDriver", zero_i64},
        {"UnityEngine.Physics2D::GetRayIntersectionAll_Internal", physics2d_empty_hits},
        {"UnityEngine.Physics2D::GetRayIntersectionAll_Internal_Injected", physics2d_empty_hits},
        {"UnityEngine.ContactFilter2D::CheckConsistency", tr_noop},
        {"UnityEngine.ContactFilter2D::CheckConsistency_Injected", tr_noop},
        {"UnityEngine.ContactFilter2D::CreateLegacyFilter", &Physics2DOps::create_legacy_filter},
        {"UnityEngine.ContactFilter2D::CreateLegacyFilter_Injected",
         &Physics2DOps::create_legacy_filter},
        {"UnityEngine.Physics2D::get_queriesHitTriggers", rt_true},
        {"UnityEngine.Physics2D::set_queriesHitTriggers", tr_noop},
        {"UnityEngine.Physics2D::get_queriesStartInColliders", rt_true},
        {"UnityEngine.Physics2D::set_queriesStartInColliders", tr_noop},
        {"UnityEngine.Physics2D::get_defaultPhysicsScene", &Physics2DOps::get_default_scene},
        {"UnityEngine.Physics2D::get_defaultPhysicsScene_Injected",
         &Physics2DOps::get_default_scene},
        {"UnityEngine.Physics2D::get_gravity", &Physics2DOps::get_gravity},
        {"UnityEngine.Physics2D::get_gravity_Injected", &Physics2DOps::get_gravity},
        {"UnityEngine.Physics2D::set_gravity", &Physics2DOps::set_gravity},
        {"UnityEngine.Physics2D::set_gravity_Injected", &Physics2DOps::set_gravity},
        {"UnityEngine.Physics2D::GetLayerCollisionMask", &Physics2DOps::get_layer_mask},
        {"UnityEngine.Physics2D::IgnoreLayerCollision", &Physics2DOps::ignore_layer_collision},
        {"UnityEngine.Physics2D::GetIgnoreLayerCollision",
         &Physics2DOps::get_ignore_layer_collision},
        {"UnityEngine.Physics2D::IgnoreCollision", &Physics2DOps::ignore_collision},
        {"UnityEngine.Physics2D::get_simulationMode", &Physics2DOps::zero_i32},
        {"UnityEngine.Physics2D::set_simulationMode", tr_noop},
        {"UnityEngine.Physics2D::SyncTransforms", tr_noop},
        {"UnityEngine.Physics2D::OverlapCircleAll_Internal", &Physics2DOps::overlap_circle_all},
        {"UnityEngine.Physics2D::OverlapCircleAll_Internal_Injected",
         &Physics2DOps::overlap_circle_all},
        {"UnityEngine.Physics2D::OverlapBoxAll_Internal", &Physics2DOps::overlap_box_all},
        {"UnityEngine.Physics2D::OverlapBoxAll_Internal_Injected", &Physics2DOps::overlap_box_all},
        {"UnityEngine.Physics2D::OverlapPointAll_Internal", &Physics2DOps::overlap_point_all},
        {"UnityEngine.Physics2D::OverlapPointAll_Internal_Injected",
         &Physics2DOps::overlap_point_all},
        {"UnityEngine.Physics2D::OverlapAreaAll_Internal", &Physics2DOps::overlap_area_all},
        {"UnityEngine.Physics2D::OverlapAreaAll_Internal_Injected",
         &Physics2DOps::overlap_area_all},
        {"UnityEngine.Physics2D::RaycastAll_Internal", physics2d_empty_hits},
        {"UnityEngine.Physics2D::RaycastAll_Internal_Injected", physics2d_empty_hits},
        {"UnityEngine.PhysicsScene2D::IsValid_Internal", rt_true},
        {"UnityEngine.PhysicsScene2D::IsValid_Internal_Injected", rt_true},
        {"UnityEngine.PhysicsScene2D::OverlapCircle_Internal", &Physics2DOps::overlap_circle_one},
        {"UnityEngine.PhysicsScene2D::OverlapCircle_Internal_Injected",
         &Physics2DOps::overlap_circle_one},
        {"UnityEngine.PhysicsScene2D::OverlapCircleArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapCircleArray_Internal_Injected",
         &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapCircleList_Internal",
         &Physics2DOps::overlap_circle_list},
        {"UnityEngine.PhysicsScene2D::OverlapCircleList_Internal_Injected",
         &Physics2DOps::overlap_circle_list},
        {"UnityEngine.PhysicsScene2D::OverlapBox_Internal", &Physics2DOps::overlap_box_one},
        {"UnityEngine.PhysicsScene2D::OverlapBox_Internal_Injected",
         &Physics2DOps::overlap_box_one},
        {"UnityEngine.PhysicsScene2D::OverlapBoxArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapBoxArray_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapBoxList_Internal", &Physics2DOps::overlap_box_list},
        {"UnityEngine.PhysicsScene2D::OverlapBoxList_Internal_Injected",
         &Physics2DOps::overlap_box_list},
        {"UnityEngine.PhysicsScene2D::OverlapPoint_Internal", &Physics2DOps::overlap_point_one},
        {"UnityEngine.PhysicsScene2D::OverlapPoint_Internal_Injected",
         &Physics2DOps::overlap_point_one},
        {"UnityEngine.PhysicsScene2D::OverlapPointArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapPointArray_Internal_Injected",
         &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapPointList_Internal",
         &Physics2DOps::overlap_point_list},
        {"UnityEngine.PhysicsScene2D::OverlapPointList_Internal_Injected",
         &Physics2DOps::overlap_point_list},
        {"UnityEngine.PhysicsScene2D::OverlapArea_Internal", &Physics2DOps::overlap_area_one},
        {"UnityEngine.PhysicsScene2D::OverlapArea_Internal_Injected",
         &Physics2DOps::overlap_area_one},
        {"UnityEngine.PhysicsScene2D::OverlapAreaArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapAreaArray_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapColliderArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapColliderArray_Internal_Injected",
         &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapColliderList_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::OverlapColliderList_Internal_Injected",
         &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::Raycast_Internal", &Physics2DOps::raycast_one},
        {"UnityEngine.PhysicsScene2D::Raycast_Internal_Injected",
         &Physics2DOps::raycast_one_inj},
        {"UnityEngine.PhysicsScene2D::RaycastArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::RaycastArray_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::RaycastList_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::RaycastList_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::CircleCast_Internal", &Physics2DOps::circlecast_one},
        {"UnityEngine.PhysicsScene2D::CircleCast_Internal_Injected",
         &Physics2DOps::circlecast_one_inj},
        {"UnityEngine.PhysicsScene2D::CircleCastArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::CircleCastArray_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::CircleCastList_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::CircleCastList_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::BoxCast_Internal", &Physics2DOps::boxcast_one},
        {"UnityEngine.PhysicsScene2D::BoxCast_Internal_Injected",
         &Physics2DOps::boxcast_one_inj},
        {"UnityEngine.PhysicsScene2D::BoxCastArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::BoxCastArray_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::BoxCastList_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::BoxCastList_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::Linecast_Internal", &Physics2DOps::linecast_one},
        {"UnityEngine.PhysicsScene2D::Linecast_Internal_Injected",
         &Physics2DOps::linecast_one_inj},
        {"UnityEngine.PhysicsScene2D::LinecastArray_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::LinecastArray_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::LinecastList_Internal", &Physics2DOps::zero_i32},
        {"UnityEngine.PhysicsScene2D::LinecastList_Internal_Injected", &Physics2DOps::zero_i32},
        {"UnityEngine.Rigidbody2D::get_position",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             Vec2 p{0.0f, 0.0f};
             if (const auto* n =
                     (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0]))
                                         : nullptr) {
                 if (n->owner_go && n->owner_go->transform) {
                     TransformWorldOps::Mat4 l2w{};
                     Quat qw = Quat::identity();
                     TransformWorldOps::compute_matrix(self, n->owner_go->transform, l2w, qw);
                     p.x = static_cast<float>(l2w.m[12]);
                     p.y = static_cast<float>(l2w.m[13]);
                 }
             }
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &p, sizeof(Vec2));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC2;
                 out_res->as.v2 = {p.x, p.y};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_position_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             Vec2 p{0.0f, 0.0f};
             if (const auto* n =
                     (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0]))
                                         : nullptr) {
                 if (n->owner_go && n->owner_go->transform) {
                     TransformWorldOps::Mat4 l2w{};
                     Quat qw = Quat::identity();
                     TransformWorldOps::compute_matrix(self, n->owner_go->transform, l2w, qw);
                     p.x = static_cast<float>(l2w.m[12]);
                     p.y = static_cast<float>(l2w.m[13]);
                 }
             }
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &p, sizeof(Vec2));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC2;
                 out_res->as.v2 = {p.x, p.y};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_position",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]));
                     n && n->owner_go && n->owner_go->transform) {
                     Vec2 p{0.0f, 0.0f};
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&p, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         p = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                     auto* tr = n->owner_go->transform;
                     if (tr->parent) {
                         TransformWorldOps::Mat4 l2w{}, pl2w{};
                         Quat qw = Quat::identity(), pq = Quat::identity();
                         TransformWorldOps::compute_matrix(self, tr, l2w, qw);
                         TransformWorldOps::compute_matrix(self, tr->parent, pl2w, pq);
                         const TransformWorldOps::Mat4 pw2l = TransformWorldOps::invert_affine(pl2w);
                         double lx = 0.0, ly = 0.0, lz = 0.0;
                         pw2l.transform_point(p.x, p.y, l2w.m[14], lx, ly, lz);
                         tr->local_position = Vec3{static_cast<float>(lx), static_cast<float>(ly),
                                                   static_cast<float>(lz)};
                     } else {
                         tr->local_position.x = p.x;
                         tr->local_position.y = p.y;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_position_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]));
                     n && n->owner_go && n->owner_go->transform) {
                     Vec2 p{0.0f, 0.0f};
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&p, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         p = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                     auto* tr = n->owner_go->transform;
                     if (tr->parent) {
                         TransformWorldOps::Mat4 l2w{}, pl2w{};
                         Quat qw = Quat::identity(), pq = Quat::identity();
                         TransformWorldOps::compute_matrix(self, tr, l2w, qw);
                         TransformWorldOps::compute_matrix(self, tr->parent, pl2w, pq);
                         const TransformWorldOps::Mat4 pw2l = TransformWorldOps::invert_affine(pl2w);
                         double lx = 0.0, ly = 0.0, lz = 0.0;
                         pw2l.transform_point(p.x, p.y, l2w.m[14], lx, ly, lz);
                         tr->local_position = Vec3{static_cast<float>(lx), static_cast<float>(ly),
                                                   static_cast<float>(lz)};
                     } else {
                         tr->local_position.x = p.x;
                         tr->local_position.y = p.y;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::MovePosition",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]));
                     n && n->owner_go && n->owner_go->transform) {
                     Vec2 p{0.0f, 0.0f};
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&p, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         p = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                     auto* tr = n->owner_go->transform;
                     if (tr->parent) {
                         TransformWorldOps::Mat4 l2w{}, pl2w{};
                         Quat qw = Quat::identity(), pq = Quat::identity();
                         TransformWorldOps::compute_matrix(self, tr, l2w, qw);
                         TransformWorldOps::compute_matrix(self, tr->parent, pl2w, pq);
                         const TransformWorldOps::Mat4 pw2l = TransformWorldOps::invert_affine(pl2w);
                         double lx = 0.0, ly = 0.0, lz = 0.0;
                         pw2l.transform_point(p.x, p.y, l2w.m[14], lx, ly, lz);
                         tr->local_position = Vec3{static_cast<float>(lx), static_cast<float>(ly),
                                                   static_cast<float>(lz)};
                     } else {
                         tr->local_position.x = p.x;
                         tr->local_position.y = p.y;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::MovePosition_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]));
                     n && n->owner_go && n->owner_go->transform) {
                     Vec2 p{0.0f, 0.0f};
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&p, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         p = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                     auto* tr = n->owner_go->transform;
                     if (tr->parent) {
                         TransformWorldOps::Mat4 l2w{}, pl2w{};
                         Quat qw = Quat::identity(), pq = Quat::identity();
                         TransformWorldOps::compute_matrix(self, tr, l2w, qw);
                         TransformWorldOps::compute_matrix(self, tr->parent, pl2w, pq);
                         const TransformWorldOps::Mat4 pw2l = TransformWorldOps::invert_affine(pl2w);
                         double lx = 0.0, ly = 0.0, lz = 0.0;
                         pw2l.transform_point(p.x, p.y, l2w.m[14], lx, ly, lz);
                         tr->local_position = Vec3{static_cast<float>(lx), static_cast<float>(ly),
                                                   static_cast<float>(lz)};
                     } else {
                         tr->local_position.x = p.x;
                         tr->local_position.y = p.y;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_velocity",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const Vec2 v = n ? n->rb2d_velocity : Vec2{0.0f, 0.0f};
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &v, sizeof(Vec2));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC2;
                 out_res->as.v2 = {v.x, v.y};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_velocity_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const Vec2 v = n ? n->rb2d_velocity : Vec2{0.0f, 0.0f};
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &v, sizeof(Vec2));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC2;
                 out_res->as.v2 = {v.x, v.y};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_velocity",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&n->rb2d_velocity, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         n->rb2d_velocity = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_velocity_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&n->rb2d_velocity, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         n->rb2d_velocity = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::AddForce",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     Vec2 f{0.0f, 0.0f};
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&f, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         f = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                     const float inv_m = (n->rb2d_mass > 1e-4f) ? (1.0f / n->rb2d_mass) : 1.0f;
                     const int32_t mode = (argc >= 3) ? argv[2].as.i32 : 0; // 0=Force, 1=Impulse
                     const float dt_scale = (mode == 1) ? 1.0f : (1.0f / 50.0f);
                     n->rb2d_velocity.x += f.x * inv_m * dt_scale;
                     n->rb2d_velocity.y += f.y * inv_m * dt_scale;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::AddForce_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     Vec2 f{0.0f, 0.0f};
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&f, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         f = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                     const float inv_m = (n->rb2d_mass > 1e-4f) ? (1.0f / n->rb2d_mass) : 1.0f;
                     const int32_t mode = (argc >= 3) ? argv[2].as.i32 : 0;
                     const float dt_scale = (mode == 1) ? 1.0f : (1.0f / 50.0f);
                     n->rb2d_velocity.x += f.x * inv_m * dt_scale;
                     n->rb2d_velocity.y += f.y * inv_m * dt_scale;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_gravityScale",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = n ? n->rb2d_gravity_scale : 1.0f;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_gravityScale",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_gravity_scale = argv[1].as.f32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_bodyType",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = n ? n->rb2d_body_type : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_bodyType",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_body_type = argv[1].as.i32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_mass",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = n ? n->rb2d_mass : 1.0f;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_mass",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_mass = argv[1].as.f32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_drag",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = n ? n->rb2d_drag : 0.0f;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_drag",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_drag = argv[1].as.f32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_angularDrag",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = n ? n->rb2d_angular_drag : 0.05f;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_angularDrag",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_angular_drag = argv[1].as.f32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_angularVelocity",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = n ? n->rb2d_angular_velocity : 0.0f;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_angularVelocity",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_angular_velocity = argv[1].as.f32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_simulated",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BOOL;
                 out_res->as.b = (n && !n->rb2d_simulated) ? 0 : 1;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_simulated",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_simulated = (argv[1].kind == PROSCENIA_VAL_BOOL)
                                             ? (argv[1].as.b != 0)
                                             : (argv[1].as.i32 != 0);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_constraints",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = n ? n->rb2d_constraints : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_constraints",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_constraints = argv[1].as.i32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_freezeRotation",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BOOL;
                 out_res->as.b = (n && (n->rb2d_constraints & 4)) ? 1 : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_freezeRotation",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     if (argv[1].as.b != 0) n->rb2d_constraints |= 4;
                     else n->rb2d_constraints &= ~4;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::get_isKinematic",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BOOL;
                 out_res->as.b = (n && n->rb2d_body_type == 1) ? 1 : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::set_isKinematic",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->rb2d_body_type = (argv[1].as.b != 0) ? 1 : 0;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Rigidbody2D::Sleep", tr_noop},
        {"UnityEngine.Rigidbody2D::WakeUp", tr_noop},
        {"UnityEngine.Rigidbody2D::IsSleeping", rt_false},
        {"UnityEngine.Rigidbody2D::IsAwake", rt_true},
        {"UnityEngine.Bounds::Contains", &BoundsOps::contains},
        {"UnityEngine.Bounds::Contains_Injected", &BoundsOps::contains},
        {"UnityEngine.Bounds::SqrDistance", &BoundsOps::sqr_distance},
        {"UnityEngine.Bounds::SqrDistance_Injected", &BoundsOps::sqr_distance},
        {"UnityEngine.Bounds::ClosestPoint", &BoundsOps::closest_point},
        {"UnityEngine.Bounds::ClosestPoint_Injected", &BoundsOps::closest_point},
        {"UnityEngine.Bounds::IntersectRayAABB", &BoundsOps::intersect_ray_aabb},
        {"UnityEngine.Bounds::IntersectRayAABB_Injected", &BoundsOps::intersect_ray_aabb},
        {"UnityEngine.Collider2D::get_bounds",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             BoundsOps::UnityBounds b{};
             if (const auto* n =
                     (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0]))
                                         : nullptr) {
                 float sx = 1.0f, sy = 1.0f;
                 if (n->owner_go && n->owner_go->transform) {
                     TransformWorldOps::Mat4 l2w{};
                     Quat qw = Quat::identity();
                     TransformWorldOps::compute_matrix(self, n->owner_go->transform, l2w, qw);
                     b.center = {static_cast<float>(l2w.m[12] + n->col2d_offset.x * l2w.m[0] +
                                                    n->col2d_offset.y * l2w.m[4]),
                                 static_cast<float>(l2w.m[13] + n->col2d_offset.x * l2w.m[1] +
                                                    n->col2d_offset.y * l2w.m[5]),
                                 static_cast<float>(l2w.m[14])};
                     sx = static_cast<float>(
                         std::sqrt(l2w.m[0] * l2w.m[0] + l2w.m[1] * l2w.m[1] + l2w.m[2] * l2w.m[2]));
                     sy = static_cast<float>(
                         std::sqrt(l2w.m[4] * l2w.m[4] + l2w.m[5] * l2w.m[5] + l2w.m[6] * l2w.m[6]));
                 } else {
                     b.center = {n->col2d_offset.x, n->col2d_offset.y, 0.0f};
                 }
                 if (n->class_id == 58) { // CircleCollider2D
                     b.extents = {n->col2d_radius * std::fabs(sx),
                                  n->col2d_radius * std::fabs(sy), 0.5f};
                 } else {
                     b.extents = {n->col2d_size.x * 0.5f * std::fabs(sx),
                                  n->col2d_size.y * 0.5f * std::fabs(sy), 0.5f};
                 }
             }
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &b, sizeof(b));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BYTES;
                 out_res->as.bytes.size = static_cast<uint32_t>(sizeof(b));
                 std::memcpy(out_res->as.bytes.data, &b, sizeof(b));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::get_bounds_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             BoundsOps::UnityBounds b{};
             if (const auto* n =
                     (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0]))
                                         : nullptr) {
                 float sx = 1.0f, sy = 1.0f;
                 if (n->owner_go && n->owner_go->transform) {
                     TransformWorldOps::Mat4 l2w{};
                     Quat qw = Quat::identity();
                     TransformWorldOps::compute_matrix(self, n->owner_go->transform, l2w, qw);
                     b.center = {static_cast<float>(l2w.m[12] + n->col2d_offset.x * l2w.m[0] +
                                                    n->col2d_offset.y * l2w.m[4]),
                                 static_cast<float>(l2w.m[13] + n->col2d_offset.x * l2w.m[1] +
                                                    n->col2d_offset.y * l2w.m[5]),
                                 static_cast<float>(l2w.m[14])};
                     sx = static_cast<float>(
                         std::sqrt(l2w.m[0] * l2w.m[0] + l2w.m[1] * l2w.m[1] + l2w.m[2] * l2w.m[2]));
                     sy = static_cast<float>(
                         std::sqrt(l2w.m[4] * l2w.m[4] + l2w.m[5] * l2w.m[5] + l2w.m[6] * l2w.m[6]));
                 } else {
                     b.center = {n->col2d_offset.x, n->col2d_offset.y, 0.0f};
                 }
                 if (n->class_id == 58) {
                     b.extents = {n->col2d_radius * std::fabs(sx),
                                  n->col2d_radius * std::fabs(sy), 0.5f};
                 } else {
                     b.extents = {n->col2d_size.x * 0.5f * std::fabs(sx),
                                  n->col2d_size.y * 0.5f * std::fabs(sy), 0.5f};
                 }
             }
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &b, sizeof(b));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BYTES;
                 out_res->as.bytes.size = static_cast<uint32_t>(sizeof(b));
                 std::memcpy(out_res->as.bytes.data, &b, sizeof(b));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::get_isTrigger",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BOOL;
                 out_res->as.b = (n && n->col2d_is_trigger) ? 1 : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::set_isTrigger",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->col2d_is_trigger = (argv[1].as.b != 0);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::get_usedByEffector",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BOOL;
                 out_res->as.b = (n && n->col2d_used_by_effector) ? 1 : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::set_usedByEffector",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->col2d_used_by_effector = (argv[1].as.b != 0);
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::get_offset",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const Vec2 v = n ? n->col2d_offset : Vec2{0.0f, 0.0f};
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &v, sizeof(Vec2));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC2;
                 out_res->as.v2 = {v.x, v.y};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::get_offset_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const Vec2 v = n ? n->col2d_offset : Vec2{0.0f, 0.0f};
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &v, sizeof(Vec2));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC2;
                 out_res->as.v2 = {v.x, v.y};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::set_offset",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&n->col2d_offset, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         n->col2d_offset = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::set_offset_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&n->col2d_offset, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         n->col2d_offset = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Collider2D::get_attachedRigidbody",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_OBJECT;
                 out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
             }
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || !h || argc < 1 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
             if (const auto* n = self->find_native(extract_native_ptr(h, argv[0]));
                 n && n->owner_go) {
                 for (const auto* c : n->owner_go->components) {
                     if (c && c->class_id == 50 && c->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                         proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
                         if (h->vtable->resolve_handle(h, c->gc_handle, &obj) ==
                                 PROSCENIA_SCRIPT_OK &&
                             out_res) {
                             out_res->as.obj = obj;
                         }
                         break;
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.BoxCollider2D::get_size",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             const Vec2 v = n ? n->col2d_size : Vec2{1.0f, 1.0f};
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &v, sizeof(Vec2));
             } else if (out_res) {
                 out_res->kind = PROSCENIA_VAL_VEC2;
                 out_res->as.v2 = {v.x, v.y};
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.BoxCollider2D::set_size",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                         std::memcpy(&n->col2d_size, argv[1].as.ptr, sizeof(Vec2));
                     } else if (argv[1].kind == PROSCENIA_VAL_VEC2) {
                         n->col2d_size = Vec2{argv[1].as.v2.x, argv[1].as.v2.y};
                     }
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.CircleCollider2D::get_radius",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             const auto* n =
                 (self && argc >= 1) ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = n ? n->col2d_radius : 0.5f;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.CircleCollider2D::set_radius",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self && argc >= 2) {
                 if (auto* n = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                     n->col2d_radius = argv[1].as.f32;
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Screen::get_width", screen_w},
        {"UnityEngine.Screen::get_height", screen_h},
        {"UnityEngine.Screen::get_dpi", screen_dpi},
        {"UnityEngine.Screen::get_fullScreen", screen_get_fs},
        {"UnityEngine.Screen::set_fullScreen", screen_set_fs},
        {"UnityEngine.Screen::get_fullScreenMode", screen_fs_mode},
        {"UnityEngine.Screen::set_fullScreenMode", screen_set_fs_mode},
        {"UnityEngine.Screen::get_fullScreenMode_Injected", screen_fs_mode},
        {"UnityEngine.Screen::set_fullScreenMode_Injected", screen_set_fs_mode},
        {"UnityEngine.Screen::get_currentResolution_Injected", screen_cur_res},
        {"UnityEngine.Screen::get_resolutions_Injected", screen_resolutions_inj},
        {"UnityEngine.Screen::get_safeArea_Injected", screen_safe_area_inj},
        {"UnityEngine.Screen::GetScreenOrientation", screen_orientation},
        {"UnityEngine.Screen::SetMSAASamples", tr_noop},
        {"UnityEngine.Screen::GetMSAASamples",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) { out_res->kind = PROSCENIA_VAL_I32; out_res->as.i32 = 1; }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Component::get_transform", go_get_transform},
        {"UnityEngine.Component::get_transform_Injected", go_get_transform_inj},
        {"UnityEngine.Component::get_gameObject", comp_get_game_object},
        {"UnityEngine.Component::get_gameObject_Injected", comp_get_game_object_inj},
        {"UnityEngine.Component::SendMessage", go_send_message},
        {"UnityEngine.Component::SendMessage_Injected", go_send_message},
        {"UnityEngine.Component::GetComponentsForListInternal", comp_get_components_list},
        {"UnityEngine.Component::GetComponentsForListInternal_Injected", comp_get_components_list},
        {"UnityEngine.GameObject::GetComponentsForListInternal", comp_get_components_list},
        {"UnityEngine.GameObject::GetComponentsForListInternal_Injected", comp_get_components_list},
        {"UnityEngine.GameObject::GetComponentsInternal", go_get_components_internal},
        {"UnityEngine.GameObject::GetComponentsInternal_Injected", go_get_components_internal},
        {"UnityEngine.GameObject::GetComponent", go_get_comp_obj},
        {"UnityEngine.GameObject::GetComponent_Injected", go_get_comp_inj},
        {"UnityEngine.GameObject::GetComponentByName", comp_get_comp_by_name_obj},
        {"UnityEngine.GameObject::GetComponentByName_Injected", comp_get_comp_by_name_inj},
        {"UnityEngine.Component::GetComponent", comp_get_comp_by_name_obj},
        {"UnityEngine.Component::GetComponent_Injected", comp_get_comp_by_name_inj},
        {"UnityEngine.GameObject::TryGetComponentInternal", go_get_comp_obj},
        {"UnityEngine.GameObject::TryGetComponentInternal_Injected", go_get_comp_inj},
        {"UnityEngine.GameObject::GetComponentInParent", go_get_comp_parent_obj},
        {"UnityEngine.GameObject::GetComponentInParent_Injected", go_get_comp_parent_inj},
        {"UnityEngine.GameObject::GetComponentInChildren", go_get_comp_child_obj},
        {"UnityEngine.GameObject::GetComponentInChildren_Injected", go_get_comp_child_inj},
        {"UnityEngine.GameObject::TryGetComponentFastPath", go_get_comp_fast_path},
        {"UnityEngine.GameObject::TryGetComponentFastPath_Injected", go_get_comp_fast_path},
        {"UnityEngine.Component::TryGetComponentFastPath", go_get_comp_fast_path},
        {"UnityEngine.Component::TryGetComponentFastPath_Injected", go_get_comp_fast_path},
        {"UnityEngine.GameObject::GetComponentFastPath", go_get_comp_fast_path},
        {"UnityEngine.GameObject::GetComponentFastPath_Injected", go_get_comp_fast_path},
        {"UnityEngine.Component::GetComponentFastPath", go_get_comp_fast_path},
        {"UnityEngine.Component::GetComponentFastPath_Injected", go_get_comp_fast_path},
        {"UnityEngine.Transform::SetParent", tr_set_parent},
        {"UnityEngine.Transform::SetParent_Injected", tr_set_parent},
        {"UnityEngine.Transform::SetPositionAndRotation",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
             if (auto* t = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(&t->local_position, argv[1].as.ptr, sizeof(Vec3));
                 } else if (argv[1].kind == PROSCENIA_VAL_VEC3) {
                     t->local_position = {argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
                 }
                 if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                     std::memcpy(&t->local_rotation, argv[2].as.ptr, sizeof(Quat));
                 } else if (argv[2].kind == PROSCENIA_VAL_QUAT ||
                            argv[2].kind == PROSCENIA_VAL_VEC4) {
                     t->local_rotation = {argv[2].as.v4.x, argv[2].as.v4.y, argv[2].as.v4.z,
                                          argv[2].as.v4.w};
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Transform::SetPositionAndRotation_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
             if (auto* t = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(&t->local_position, argv[1].as.ptr, sizeof(Vec3));
                 } else if (argv[1].kind == PROSCENIA_VAL_VEC3) {
                     t->local_position = {argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
                 }
                 if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                     std::memcpy(&t->local_rotation, argv[2].as.ptr, sizeof(Quat));
                 } else if (argv[2].kind == PROSCENIA_VAL_QUAT ||
                            argv[2].kind == PROSCENIA_VAL_VEC4) {
                     t->local_rotation = {argv[2].as.v4.x, argv[2].as.v4.y, argv[2].as.v4.z,
                                          argv[2].as.v4.w};
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Transform::GetPositionAndRotation",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
             Vec3 pos = Vec3::zero();
             Quat rot = Quat::identity();
             if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                 TransformWorldOps::Mat4 l2w{};
                 TransformWorldOps::compute_matrix(self, nat, l2w, rot);
                 pos = Vec3{static_cast<float>(l2w.m[12]), static_cast<float>(l2w.m[13]),
                            static_cast<float>(l2w.m[14])};
             }
             if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
             }
             if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 std::memcpy(argv[2].as.ptr, &rot, sizeof(Quat));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Transform::GetPositionAndRotation_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
             Vec3 pos = Vec3::zero();
             Quat rot = Quat::identity();
             if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                 TransformWorldOps::Mat4 l2w{};
                 TransformWorldOps::compute_matrix(self, nat, l2w, rot);
                 pos = Vec3{static_cast<float>(l2w.m[12]), static_cast<float>(l2w.m[13]),
                            static_cast<float>(l2w.m[14])};
             }
             if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
             }
             if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 std::memcpy(argv[2].as.ptr, &rot, sizeof(Quat));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Transform::GetLocalPositionAndRotation",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
             Vec3 pos = Vec3::zero();
             Quat rot = Quat::identity();
             if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                 pos = nat->local_position;
                 rot = nat->local_rotation;
             }
             if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
             }
             if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 std::memcpy(argv[2].as.ptr, &rot, sizeof(Quat));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Transform::GetLocalPositionAndRotation_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
             Vec3 pos = Vec3::zero();
             Quat rot = Quat::identity();
             if (const auto* nat = self->find_native(extract_native_ptr(h, argv[0]))) {
                 pos = nat->local_position;
                 rot = nat->local_rotation;
             }
             if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 std::memcpy(argv[1].as.ptr, &pos, sizeof(Vec3));
             }
             if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 std::memcpy(argv[2].as.ptr, &rot, sizeof(Quat));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Transform::SetLocalPositionAndRotation",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
             if (auto* t = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(&t->local_position, argv[1].as.ptr, sizeof(Vec3));
                 } else if (argv[1].kind == PROSCENIA_VAL_VEC3) {
                     t->local_position = {argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
                 }
                 if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                     std::memcpy(&t->local_rotation, argv[2].as.ptr, sizeof(Quat));
                 } else if (argv[2].kind == PROSCENIA_VAL_QUAT ||
                            argv[2].kind == PROSCENIA_VAL_VEC4) {
                     t->local_rotation = {argv[2].as.v4.x, argv[2].as.v4.y, argv[2].as.v4.z,
                                          argv[2].as.v4.w};
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Transform::SetLocalPositionAndRotation_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (!self || argc < 3) return PROSCENIA_SCRIPT_OK;
             if (auto* t = self->find_native_mut(extract_native_ptr(h, argv[0]))) {
                 if (argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                     std::memcpy(&t->local_position, argv[1].as.ptr, sizeof(Vec3));
                 } else if (argv[1].kind == PROSCENIA_VAL_VEC3) {
                     t->local_position = {argv[1].as.v3.x, argv[1].as.v3.y, argv[1].as.v3.z};
                 }
                 if (argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                     std::memcpy(&t->local_rotation, argv[2].as.ptr, sizeof(Quat));
                 } else if (argv[2].kind == PROSCENIA_VAL_QUAT ||
                            argv[2].kind == PROSCENIA_VAL_VEC4) {
                     t->local_rotation = {argv[2].as.v4.x, argv[2].as.v4.y, argv[2].as.v4.z,
                                          argv[2].as.v4.w};
                 }
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Transform::get_parent", tr_get_parent_obj},
        {"UnityEngine.Transform::get_parent_Injected", tr_get_parent_inj},
        {"UnityEngine.Transform::GetParent", tr_get_parent_obj},
        {"UnityEngine.Transform::GetParent_Injected", tr_get_parent_inj},
        {"UnityEngine.Transform::get_localToWorldMatrix_Injected", tr_get_local_to_world},
        {"UnityEngine.Transform::get_worldToLocalMatrix_Injected", tr_get_world_to_local},
        {"UnityEngine.Transform::InverseTransformPoint_Injected", tr_inverse_transform_point},
        {"UnityEngine.Transform::TransformPoint_Injected", tr_transform_point},
        {"UnityEngine.Transform::TransformDirection_Injected", &TransformDirOps::transform_dir},
        {"UnityEngine.Transform::InverseTransformDirection_Injected",
         &TransformDirOps::inv_transform_dir},
        {"UnityEngine.Transform::TransformVector_Injected", &TransformDirOps::transform_vec},
        {"UnityEngine.Transform::InverseTransformVector_Injected",
         &TransformDirOps::inv_transform_vec},
        {"UnityEngine.Transform::IsChildOf", tr_is_child_of},
        {"UnityEngine.Transform::IsChildOf_Injected", tr_is_child_of},
        {"UnityEngine.Transform::set_parent_Injected", tr_set_parent},
        {"UnityEngine.Transform::get_hasChanged", app_get_is_editor},
        {"UnityEngine.Transform::get_hasChanged_Injected", app_get_is_editor},
        {"UnityEngine.Transform::set_hasChanged", tr_noop},
        {"UnityEngine.Transform::set_hasChanged_Injected", tr_noop},
        {"UnityEngine.Transform::get_childCount", tr_get_child_count},
        {"UnityEngine.Transform::get_childCount_Injected", tr_get_child_count},
        {"UnityEngine.Transform::GetChild", tr_get_child_obj},
        {"UnityEngine.Transform::GetChild_Injected", tr_get_child},
        {"UnityEngine.Transform::DetachChildren", tr_detach_children},
        {"UnityEngine.Transform::DetachChildren_Injected", tr_detach_children},
        {"UnityEngine.Transform::FindRelativeTransformWithPath", tr_find_relative_obj},
        {"UnityEngine.Transform::FindRelativeTransformWithPath_Injected", tr_find_relative_inj},
        {"UnityEngine.Transform::GetSiblingIndex", tr_get_sibling_index},
        {"UnityEngine.Transform::GetSiblingIndex_Injected", tr_get_sibling_index},
        {"UnityEngine.Transform::SetSiblingIndex", tr_set_sibling_index},
        {"UnityEngine.Transform::SetSiblingIndex_Injected", tr_set_sibling_index},
        {"UnityEngine.Transform::SetAsFirstSibling", tr_set_as_first_sibling},
        {"UnityEngine.Transform::SetAsFirstSibling_Injected", tr_set_as_first_sibling},
        {"UnityEngine.Transform::SetAsLastSibling", tr_set_as_last_sibling},
        {"UnityEngine.Transform::SetAsLastSibling_Injected", tr_set_as_last_sibling},
        {"UnityEngine.Transform::get_root", tr_get_root_obj},
        {"UnityEngine.Transform::get_root_Injected", tr_get_root},
        {"UnityEngine.Transform::set_localPosition", tr_set_local_pos},
        {"UnityEngine.Transform::set_localPosition_Injected", tr_set_local_pos},
        {"UnityEngine.Transform::get_localPosition_Injected", tr_get_local_pos},
        {"UnityEngine.Transform::set_position_Injected", tr_set_vec3},
        {"UnityEngine.Transform::get_position", tr_get_vec3},
        {"UnityEngine.Transform::get_position_Injected", tr_get_vec3},
        {"UnityEngine.Transform::set_rotation_Injected", tr_set_world_quat},
        {"UnityEngine.Transform::get_rotation_Injected", tr_get_world_quat},
        {"UnityEngine.Transform::set_localRotation_Injected", tr_set_quat},
        {"UnityEngine.Transform::get_localRotation_Injected", tr_get_quat},
        {"UnityEngine.Transform::set_localScale_Injected", tr_set_scale},
        {"UnityEngine.Transform::get_localScale_Injected", tr_get_scale},
        {"UnityEngine.Transform::get_lossyScale_Injected", tr_get_lossy_scale},
        {"UnityEngine.RectTransform::get_anchorMin_Injected", rt_get_anchor_min},
        {"UnityEngine.RectTransform::set_anchorMin_Injected", rt_set_anchor_min},
        {"UnityEngine.RectTransform::get_anchorMax_Injected", rt_get_anchor_max},
        {"UnityEngine.RectTransform::set_anchorMax_Injected", rt_set_anchor_max},
        {"UnityEngine.RectTransform::get_anchoredPosition_Injected", rt_get_anchored_pos},
        {"UnityEngine.RectTransform::set_anchoredPosition_Injected", rt_set_anchored_pos},
        {"UnityEngine.RectTransform::get_sizeDelta_Injected", rt_get_size_delta},
        {"UnityEngine.RectTransform::set_sizeDelta_Injected", rt_set_size_delta},
        {"UnityEngine.RectTransform::get_pivot_Injected", rt_get_pivot},
        {"UnityEngine.RectTransform::set_pivot_Injected", rt_set_pivot},
        {"UnityEngine.RectTransform::get_rect_Injected", rt_get_rect},
        {"UnityEngine.RectTransform::set_sendChildDimensionsChange", tr_noop},
        {"UnityEngine.RectTransform::set_sendChildDimensionsChange_Injected", tr_noop},
        {"UnityEngine.RectTransform::get_sendChildDimensionsChange", app_get_is_editor},
        {"UnityEngine.RectTransform::get_sendChildDimensionsChange_Injected", app_get_is_editor},
        {"UnityEngine.RectTransform::ForceUpdateRectTransforms_Injected", tr_noop},
        {"UnityEngine.Object::get_hideFlags", zero_i32},
        {"UnityEngine.Object::set_hideFlags", tr_noop},
        {"UnityEngine.Object::Destroy", obj_destroy},
        {"UnityEngine.Object::Destroy_Injected", obj_destroy},
        {"UnityEngine.Object::DestroyImmediate", obj_destroy_immediate},
        {"UnityEngine.Object::DestroyImmediate_Injected", obj_destroy_immediate},
        {"UnityEngine.SystemInfo::GetCompatibleFormat", sysinfo_compatible_fmt},
        {"UnityEngine.SystemInfo::IsFormatSupported", sysinfo_format_supported},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceType", sysinfo_gfx_device_type},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceVendor", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceVendor_Injected", sysinfo_vendor},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceName", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceName_Injected", sysinfo_gpu_name},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceVersion", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetGraphicsDeviceVersion_Injected", sysinfo_gpu_ver},
        {"UnityEngine.SystemInfo::GetGraphicsShaderLevel", sysinfo_shader_level},
        {"UnityEngine.SystemInfo::SupportsComputeShaders", rt_true},
        {"UnityEngine.SystemInfo::SupportsInstancing", rt_true},
        {"UnityEngine.SystemInfo::GetDeviceModel", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetDeviceModel_Injected", sysinfo_gpu_name},
        {"UnityEngine.SystemInfo::GetOperatingSystem", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetOperatingSystem_Injected", sysinfo_vendor},
        {"UnityEngine.SystemInfo::GetProcessorType", sysinfo_gpu_name_str},
        {"UnityEngine.SystemInfo::GetProcessorType_Injected", sysinfo_vendor},
        {"UnityEngine.SystemInfo::SupportsRenderTextureFormat", rt_true},
        {"UnityEngine.SystemInfo::SupportsTextureFormat", rt_true},
        {"UnityEngine.SystemInfo::GetMaxTextureSize", sysinfo_max_tex_size},
        {"UnityEngine.SystemInfo::get_systemMemorySize", sysinfo_mem_mb},
        {"UnityEngine.SystemInfo::GetPhysicalMemoryMB", sysinfo_mem_mb},
        {"UnityEngine.SystemInfo::get_graphicsMemorySize", sysinfo_vram_mb},
        {"UnityEngine.SystemInfo::GetGraphicsMemorySize", sysinfo_vram_mb},
        {"UnityEngine.SystemInfo::get_maxGraphicsBufferSize", sysinfo_max_gfx_buf},
        {"UnityEngine.SystemInfo::MaxGraphicsBufferSize", sysinfo_max_gfx_buf},
        {"UnityEngine.Quaternion::Internal_ToEulerRad", quat_to_euler_rad},
        {"UnityEngine.Quaternion::Internal_ToEulerRad_Injected", quat_to_euler_rad},
        {"UnityEngine.Quaternion::Internal_FromEulerRad", quat_from_euler_rad},
        {"UnityEngine.Quaternion::Internal_FromEulerRad_Injected", quat_from_euler_rad},
        {"UnityEngine.Quaternion::Internal_ToAxisAngleRad", &QuatOps::to_axis_angle_rad},
        {"UnityEngine.Quaternion::Internal_ToAxisAngleRad_Injected", &QuatOps::to_axis_angle_rad},
        {"UnityEngine.Quaternion::Inverse", &QuatOps::inverse},
        {"UnityEngine.Quaternion::Inverse_Injected", &QuatOps::inverse},
        {"UnityEngine.Quaternion::Lerp", &QuatOps::lerp},
        {"UnityEngine.Quaternion::Lerp_Injected", &QuatOps::lerp},
        {"UnityEngine.Quaternion::LerpUnclamped", &QuatOps::lerp_unclamped},
        {"UnityEngine.Quaternion::LerpUnclamped_Injected", &QuatOps::lerp_unclamped},
        {"UnityEngine.Quaternion::Slerp", &QuatOps::slerp},
        {"UnityEngine.Quaternion::Slerp_Injected", &QuatOps::slerp},
        {"UnityEngine.Quaternion::SlerpUnclamped", &QuatOps::slerp_unclamped},
        {"UnityEngine.Quaternion::SlerpUnclamped_Injected", &QuatOps::slerp_unclamped},
        {"UnityEngine.Quaternion::AngleAxis", &QuatOps::angle_axis},
        {"UnityEngine.Quaternion::AngleAxis_Injected", &QuatOps::angle_axis},
        {"UnityEngine.Quaternion::LookRotation", &QuatOps::look_rotation},
        {"UnityEngine.Quaternion::LookRotation_Injected", &QuatOps::look_rotation},
        {"UnityEngine.Quaternion::FromToRotation", &QuatOps::from_to},
        {"UnityEngine.Quaternion::FromToRotation_Injected", &QuatOps::from_to},
        {"UnityEngine.Matrix4x4::TRS_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 4 && argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr &&
                 argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr &&
                 argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr &&
                 argv[3].kind == PROSCENIA_VAL_PTR && argv[3].as.ptr) {
                 float pos[3]{}, q[4]{}, s[3]{};
                 std::memcpy(pos, argv[0].as.ptr, sizeof(pos));
                 std::memcpy(q, argv[1].as.ptr, sizeof(q));
                 std::memcpy(s, argv[2].as.ptr, sizeof(s));
                 const float x = q[0], y = q[1], z = q[2], w = q[3];
                 const float xx = x * x, yy = y * y, zz = z * z;
                 const float xy = x * y, xz = x * z, yz = y * z;
                 const float wx = w * x, wy = w * y, wz = w * z;
                 // Unity Matrix4x4 is column-major: m[col * 4 + row].
                 float m[16]{};
                 m[0] = (1.0f - 2.0f * (yy + zz)) * s[0];
                 m[1] = (2.0f * (xy + wz)) * s[0];
                 m[2] = (2.0f * (xz - wy)) * s[0];
                 m[3] = 0.0f;
                 m[4] = (2.0f * (xy - wz)) * s[1];
                 m[5] = (1.0f - 2.0f * (xx + zz)) * s[1];
                 m[6] = (2.0f * (yz + wx)) * s[1];
                 m[7] = 0.0f;
                 m[8] = (2.0f * (xz + wy)) * s[2];
                 m[9] = (2.0f * (yz - wx)) * s[2];
                 m[10] = (1.0f - 2.0f * (xx + yy)) * s[2];
                 m[11] = 0.0f;
                 m[12] = pos[0];
                 m[13] = pos[1];
                 m[14] = pos[2];
                 m[15] = 1.0f;
                 std::memcpy(argv[3].as.ptr, m, sizeof(m));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Matrix4x4::Ortho_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 7 && argv[6].kind == PROSCENIA_VAL_PTR && argv[6].as.ptr) {
                 const float l = (argv[0].kind == PROSCENIA_VAL_F32) ? argv[0].as.f32 : -1.0f;
                 const float r = (argv[1].kind == PROSCENIA_VAL_F32) ? argv[1].as.f32 : 1.0f;
                 const float b = (argv[2].kind == PROSCENIA_VAL_F32) ? argv[2].as.f32 : -1.0f;
                 const float t = (argv[3].kind == PROSCENIA_VAL_F32) ? argv[3].as.f32 : 1.0f;
                 const float zn = (argv[4].kind == PROSCENIA_VAL_F32) ? argv[4].as.f32 : -1.0f;
                 const float zf = (argv[5].kind == PROSCENIA_VAL_F32) ? argv[5].as.f32 : 1.0f;
                 const float dx = (std::fabs(r - l) > 1e-6f) ? (r - l) : 1.0f;
                 const float dy = (std::fabs(t - b) > 1e-6f) ? (t - b) : 1.0f;
                 const float dz = (std::fabs(zf - zn) > 1e-6f) ? (zf - zn) : 1.0f;
                 float m[16]{};
                 m[0] = 2.0f / dx;
                 m[5] = 2.0f / dy;
                 m[10] = -2.0f / dz;
                 m[12] = -(r + l) / dx;
                 m[13] = -(t + b) / dy;
                 m[14] = -(zf + zn) / dz;
                 m[15] = 1.0f;
                 std::memcpy(argv[6].as.ptr, m, sizeof(m));
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Matrix4x4::Inverse_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
                 argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
                 return PROSCENIA_SCRIPT_OK;
             }
             float m[16]{};
             std::memcpy(m, argv[0].as.ptr, sizeof(m));
             double inv[16]{};
             inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] +
                      m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
             inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] -
                      m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
             inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] +
                      m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
             inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] -
                       m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
             inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] -
                      m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
             inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] +
                      m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
             inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] -
                      m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
             inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] +
                       m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
             inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] +
                      m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
             inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] -
                      m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
             inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] +
                       m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
             inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] -
                       m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
             inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] -
                      m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
             inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] +
                      m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
             inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] -
                       m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
             inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] +
                       m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
             const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
             float out[16]{};
             if (std::fabs(det) > 1e-12) {
                 const double idet = 1.0 / det;
                 for (int i = 0; i < 16; ++i) out[i] = static_cast<float>(inv[i] * idet);
             } else {
                 out[0] = out[5] = out[10] = out[15] = 1.0f;
             }
             std::memcpy(argv[1].as.ptr, out, sizeof(out));
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Cursor::SetCursor", tr_noop},
        {"UnityEngine.Cursor::SetCursor_Injected", tr_noop},
        {"UnityEngine.Cursor::get_lockState", cam_zero_i32},
        {"UnityEngine.Cursor::set_lockState", tr_noop},
        {"UnityEngine.Cursor::get_visible", rt_true},
        {"UnityEngine.Cursor::set_visible", tr_noop},
        {"UnityEngine.SystemInfo::UsesReversedZBuffer", app_get_is_editor},
        {"UnityEngine.SystemInfo::HasHiddenSurfaceRemovalOnGPU", app_get_is_editor},
        {"UnityEngine.ImageConversion::LoadImage", image_conversion_load_image},
        {"UnityEngine.ImageConversion::LoadImage_Injected", image_conversion_load_image},
        {"UnityEngine.ImageConversion::EncodeToPNG", image_conversion_encode_png},
        {"UnityEngine.ImageConversion::EncodeToPNG_Injected", image_conversion_encode_png},
        {"UnityEngine.ImageConversion::EncodeToJPG", image_conversion_encode_png},
        {"UnityEngine.ImageConversion::EncodeToJPG_Injected", image_conversion_encode_png},
        {"UnityEngine.DebugLogHandler::Internal_Log", debug_internal_log},
        {"UnityEngine.DebugLogHandler::Internal_Log_Injected", debug_internal_log},
        {"UnityEngine.DebugLogHandler::Internal_LogException", debug_internal_log_exception},
        {"UnityEngine.DebugLogHandler::Internal_LogException_Injected",
         debug_internal_log_exception},
        {"UnityEngine.Debug::get_isDebugBuild", app_get_is_editor},
        {"UnityEngine.Awaitable::WireupNextFrameAndEndOfFrameCallbacks", awaitable_wireup},
        {"UnityEngine.RenderAs2DUtil::InitializeCanRenderAs2D", tr_noop},
        {"UnityEngine.RenderAs2DUtil::DisposeCanRenderAs2D", tr_noop},
        {"UnityEngine.Object::FindObjectsByType", obj_find_objects},
        {"UnityEngine.Object::FindObjectsByType_Injected", obj_find_objects},
        {"UnityEngine.Object::FindObjectsOfType", obj_find_objects},
        {"UnityEngine.Object::FindObjectsOfTypeAll", obj_find_objects},
        {"UnityEngine.Application::get_platform", app_get_platform},
        {"UnityEngine.Application::get_systemLanguage", app_get_system_language},
        {"UnityEngine.Application::get_isPlaying", app_get_is_playing},
        {"UnityEngine.Application::get_isFocused", app_get_is_focused},
        {"UnityEngine.Application::get_isEditor", app_get_is_editor},
        {"UnityEngine.Application::get_isBatchMode", app_get_is_editor},
        {"UnityEngine.Application::get_runInBackground", app_get_is_playing},
        {"UnityEngine.Application::set_runInBackground", tr_noop},
        {"UnityEngine.Application::Quit", app_quit},
        {"UnityEngine.Application::Quit(System.Int32)", app_quit},
        {"UnityEngine.Application::get_targetFrameRate", app_get_target_fps},
        {"UnityEngine.Application::set_targetFrameRate", tr_noop},
        {"UnityEngine.Application::get_dataPath", app_get_data_path_str},
        {"UnityEngine.Application::get_dataPath_Injected", app_get_data_path},
        {"UnityEngine.Application::get_streamingAssetsPath", app_get_streaming_path_str},
        {"UnityEngine.Application::get_streamingAssetsPath_Injected", app_get_streaming_path},
        {"UnityEngine.Application::get_persistentDataPath", app_get_persistent_path_str},
        {"UnityEngine.Application::get_persistentDataPath_Injected", app_get_persistent_path},
        {"UnityEngine.Application::get_temporaryCachePath", app_get_temp_path_str},
        {"UnityEngine.Application::get_temporaryCachePath_Injected", app_get_temp_path},
        {"UnityEngine.Application::get_consoleLogPath", app_get_console_log_path_str},
        {"UnityEngine.Application::get_consoleLogPath_Injected", app_get_console_log_path},
        {"UnityEngine.Application::get_companyName", app_get_company_name_str},
        {"UnityEngine.Application::get_companyName_Injected", app_get_company_name},
        {"UnityEngine.Application::get_productName", app_get_product_name_str},
        {"UnityEngine.Application::get_productName_Injected", app_get_product_name},
        {"UnityEngine.Application::get_version", app_get_version_str},
        {"UnityEngine.Application::get_version_Injected", app_get_version},
        {"UnityEngine.Application::get_unityVersion_Injected", app_get_version},
        {"UnityEngine.Application::OpenURL_Injected", tr_noop},
        {"UnityEngine.LayerMask::LayerToName_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (self) {
                 self->ensure_tag_manager_loaded();
             }
             if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                 const int32_t layer = (argv[0].kind == PROSCENIA_VAL_I32) ? argv[0].as.i32 : -1;
                 static const std::u16string kEmpty;
                 const std::u16string* s = &kEmpty;
                 if (self && layer >= 0 &&
                     static_cast<size_t>(layer) < self->layer_names_utf16_.size()) {
                     s = &self->layer_names_utf16_[static_cast<size_t>(layer)];
                 }
                 auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
                 span->begin = s->c_str();
                 span->length = static_cast<int32_t>(s->size());
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.LayerMask::NameToLayer_Injected",
         [](void* ud, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             int32_t layer = -1;
             if (argc >= 1) {
                 const std::string name = uwr_read_span_or_str(argv[0]);
                 if (self && self->tag_manager_loaded_) {
                     for (size_t i = 0; i < self->layer_names_utf8_.size(); ++i) {
                         if (!name.empty() && self->layer_names_utf8_[i] == name) {
                             layer = static_cast<int32_t>(i);
                             break;
                         }
                     }
                 } else {
                     if (name == "Default") layer = 0;
                     else if (name == "TransparentFX") layer = 1;
                     else if (name == "Ignore Raycast") layer = 2;
                     else if (name == "Water") layer = 4;
                     else if (name == "UI") layer = 5;
                 }
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = layer;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Bindings.BindingsAllocator::Free", bindings_free},
        {"UnityEngine.TextAsset::get_text", text_get_text},
        {"UnityEngine.TextAsset::get_text_Injected", text_get_text},
        {"UnityEngine.TextAsset::get_bytes", text_get_bytes},
        {"UnityEngine.TextAsset::get_bytes_Injected", text_get_bytes},
        {"UnityEngine.TextAsset::Internal_CreateInstance", text_internal_create},
        {"UnityEngine.TextAsset::GetDataPtr", text_data_ptr},
        {"UnityEngine.TextAsset::GetDataPtr_Injected", text_data_ptr},
        {"UnityEngine.TextAsset::GetDataSize", text_data_size},
        {"UnityEngine.TextAsset::GetDataSize_Injected", text_data_size},
        {"UnityEngine.Resources::Load", resources_load},
        {"UnityEngine.Resources::LoadAll", resources_load_all},
        {"UnityEngine.ResourcesAPIInternal::Load", resources_load},
        {"UnityEngine.ResourcesAPIInternal::Load_Injected", resources_load_inj},
        {"UnityEngine.ResourcesAPIInternal::LoadAll", resources_load_all},
        {"UnityEngine.ResourcesAPIInternal::LoadAll_Injected", resources_load_all},
        {"UnityEngine.ResourcesAPIInternal::LoadAsyncInternal_Injected",
         resources_load_async_inj},
        {"UnityEngine.ResourcesAPIInternal::FindShaderByName_Injected", resources_find_shader},
        {"UnityEngine.Time::get_fixedDeltaTime", time_fixed_delta},
        {"UnityEngine.LowLevel.PlayerLoop::GetCurrentPlayerLoopInternal", player_loop_get_current},
        {"UnityEngine.LowLevel.PlayerLoop::GetDefaultPlayerLoopInternal", player_loop_get_default},
        {"UnityEngine.LowLevel.PlayerLoop::SetPlayerLoopInternal", player_loop_set_current},
        {"UnityEngine.Motion::get_isLooping", motion_is_looping},
        {"UnityEngine.Motion::get_isLooping_Injected", motion_is_looping},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::CreateJobReflectionData",
         jobs_create_refl_data},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::Schedule_Injected", jobs_schedule_inj},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelFor_Injected",
         jobs_schedule_parallel_for_inj},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::GetWorkStealingRange",
         jobs_get_work_stealing_range},
        {"Unity.Jobs.JobHandle::Complete", jobs_complete_noop},
        {"Unity.Jobs.JobHandle::ScheduleBatchedJobsAndIsCompleted", rt_true},
        {"Unity.Jobs.JobHandle::CombineDependenciesInternal2_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 std::memset(argv[2].as.ptr, 0, 16u);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"Unity.Jobs.JobHandle::CombineDependenciesInternalPtr_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
                 std::memset(argv[2].as.ptr, 0, 16u);
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::set_JobCompilerEnabled", tr_noop},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobCompilerEnabled", rt_false},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_ThreadIndexCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 1;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobWorkerCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 1;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_JobWorkerMaximumCount",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 1;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_ThreadIndex", zero_i32},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_IsExecutingJob", rt_false},
        {"Unity.Jobs.LowLevel.Unsafe.JobsUtility::get_CacheLineSize",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = 64;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"Unity.Jobs.JobHandle::ScheduleBatchedJobs", jobs_complete_noop},
        {"Unity.Jobs.JobHandle::ScheduleBatchedJobsAndComplete", jobs_complete_noop},
        {"UnityEngine.ComputeBuffer::InitBuffer", cb_init},
        {"UnityEngine.ComputeBuffer::InitBuffer_Injected", cb_init},
        {"UnityEngine.ComputeBuffer::DestroyBuffer", cb_destroy},
        {"UnityEngine.ComputeBuffer::DestroyBuffer_Injected", cb_destroy},
        {"UnityEngine.ComputeBuffer::IsValidBuffer", cb_is_valid},
        {"UnityEngine.ComputeBuffer::IsValidBuffer_Injected", cb_is_valid},
        {"UnityEngine.ComputeBuffer::get_count", cb_get_count},
        {"UnityEngine.ComputeBuffer::get_count_Injected", cb_get_count},
        {"UnityEngine.ComputeBuffer::get_stride", cb_get_stride},
        {"UnityEngine.ComputeBuffer::get_stride_Injected", cb_get_stride},
        {"UnityEngine.Shader::SetGlobalBufferImpl", tr_noop},
        {"UnityEngine.Shader::SetGlobalBufferImpl_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalConstantBufferImpl", tr_noop},
        {"UnityEngine.Shader::SetGlobalConstantBufferImpl_Injected", tr_noop},
        {"UnityEngine.Shader::SetGlobalGraphicsBufferImpl", tr_noop},
        {"UnityEngine.Shader::SetGlobalGraphicsBufferImpl_Injected", tr_noop},
        {"Unity.Burst.LowLevel.BurstCompilerService::CompileAsyncDelegateMethod", tr_noop},
        {"Unity.Burst.LowLevel.BurstCompilerService::CompileAsyncDelegateMethod_Injected",
         tr_noop},
        {"Unity.Burst.LowLevel.BurstCompilerService::GetAsyncCompiledAsyncDelegateMethod",
         burst_null_ptr},
        {"Unity.Burst.LowLevel.BurstCompilerService::GetOrCreateSharedMemory",
         burst_get_shared_mem},
        {"Unity.Burst.LowLevel.BurstCompilerService::RuntimeLog", tr_noop},
        {"Unity.Burst.LowLevel.BurstCompilerService::get_IsInitialized", rt_false},
        {"Unity.Burst.LowLevel.BurstCompilerService::LoadAdditionalLibrary", rt_false},
        {"UnityEngine.MonoBehaviour::InvokeDelayed", tr_noop},
        {"UnityEngine.MonoBehaviour::OnCancellationTokenCreated", tr_noop},
        {"UnityEngine.MonoBehaviour::OnCancellationTokenCreated_Injected", tr_noop},
        {"UnityEngine.SubsystemManager::StaticConstructScriptingClassMap", tr_noop},
        {"UnityEngine.Profiling.Profiler::get_enabled", rt_false},
        {"UnityEngine.Profiling.Profiler::get_supported", rt_false},
        {"UnityEngine.Hash128::Parse_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
                 return PROSCENIA_SCRIPT_OK;
             }
             uint8_t bytes[16] = {};
             std::string hex;
             if (argv[0].kind == PROSCENIA_VAL_UTF8_VIEW && argv[0].as.utf8.data) {
                 hex.assign(argv[0].as.utf8.data, argv[0].as.utf8.length);
             } else if (argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr) {
                 const auto* span = static_cast<const ManagedSpanWrapper*>(argv[0].as.ptr);
                 if (span->begin && span->length > 0) {
                     const auto* u16 = static_cast<const char16_t*>(span->begin);
                     for (int32_t i = 0; i < span->length && i < 32; ++i) {
                         if (u16[i] < 0x80u) hex.push_back(static_cast<char>(u16[i]));
                     }
                 }
             }
             auto hval = [](char c) noexcept -> int {
                 if (c >= '0' && c <= '9') return c - '0';
                 if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                 if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                 return -1;
             };
             for (size_t i = 0; i < 16u && i * 2u + 1u < hex.size(); ++i) {
                 const int hi = hval(hex[i * 2u]);
                 const int lo = hval(hex[i * 2u + 1u]);
                 if (hi >= 0 && lo >= 0) {
                     bytes[i] = static_cast<uint8_t>((hi << 4) | lo);
                 }
             }
             std::memcpy(argv[1].as.ptr, bytes, 16u);
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Hash128::Hash128ToStringImpl_Injected",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (argc < 2 || argv[0].kind != PROSCENIA_VAL_PTR || !argv[0].as.ptr ||
                 argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
                 return PROSCENIA_SCRIPT_OK;
             }
             thread_local char16_t s_hex[33] = {};
             static constexpr char16_t kHex[] = u"0123456789abcdef";
             const auto* bytes = static_cast<const uint8_t*>(argv[0].as.ptr);
             for (size_t i = 0; i < 16u; ++i) {
                 s_hex[i * 2u] = kHex[bytes[i] >> 4u];
                 s_hex[i * 2u + 1u] = kHex[bytes[i] & 0xFu];
             }
             s_hex[32] = 0;
             auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
             span->begin = s_hex;
             span->length = 32;
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Object::ToString_Injected",
         [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             auto* self = static_cast<UnityObjectBridge*>(ud);
             if (argc < 2 || argv[1].kind != PROSCENIA_VAL_PTR || !argv[1].as.ptr) {
                 return PROSCENIA_SCRIPT_OK;
             }
             auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
             const auto* nat = self ? self->find_native(extract_native_ptr(h, argv[0])) : nullptr;
             if (nat && !nat->name_utf16.empty()) {
                 span->begin = nat->name_utf16.data();
                 span->length = static_cast<int32_t>(nat->name_utf16.size());
             } else {
                 static const char16_t kFallback[] = u"UnityEngine.Object";
                 span->begin = kFallback;
                 span->length = 18;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.MonoBehaviour::Internal_CancelInvokeAll", tr_noop},
        {"UnityEngine.MonoBehaviour::Internal_CancelInvokeAll_Injected", tr_noop},
        {"UnityEngine.MonoBehaviour::CancelInvoke", tr_noop},
        {"UnityEngine.MonoBehaviour::Internal_IsInvokingAll", rt_false},
        {"UnityEngine.MonoBehaviour::IsInvoking", rt_false},
        {"UnityEngine.Resources::UnloadUnusedAssets", resources_unload_unused},
        {"UnityEngine.Resources::UnloadUnusedAssets_Injected", resources_unload_unused_inj},
        {"UnityEngine.ResourcesAPIInternal::UnloadAsset", resources_unload_asset},
        {"UnityEngine.ResourcesAPIInternal::UnloadAsset_Injected", resources_unload_asset},
        {"UnityEngine.ResourcesAPIInternal::FindObjectsOfTypeAll", resources_find_all},
        {"UnityEngine.JsonUtility::FromJsonInternal", json_from_internal},
        {"UnityEngine.JsonUtility::FromJsonInternal_Injected", json_from_internal},
        {"UnityEngine.JsonUtility::ToJsonInternal", json_to_internal},
        {"UnityEngine.JsonUtility::ToJsonInternal_Injected", json_to_internal},
        {"UnityEngine.ScriptableObject::CreateScriptableObjectInstanceFromType", so_create_from_type},
        {"UnityEngine.ScriptableObject::CreateScriptableObjectInstanceFromType_Injected",
         so_create_from_type_inj},
        {"UnityEngine.ScriptableObject::CreateScriptableObject", so_attach_native},
        {"UnityEngine.Random::InitState",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t*, proscenia_error_buf_t*) -> proscenia_script_status_t {
             const uint32_t seed = (argc >= 1) ? static_cast<uint32_t>(argv[0].as.i32) : 0x6D2B79F5u;
             RandomHelper::seed(seed);
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Random::get_state", &RandomHelper::get_state},
        {"UnityEngine.Random::get_state_Injected", &RandomHelper::get_state},
        {"UnityEngine.Random::set_state", &RandomHelper::set_state},
        {"UnityEngine.Random::set_state_Injected", &RandomHelper::set_state},
        {"UnityEngine.Random::get_value",
         [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = RandomHelper::next_f01();
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Random::get_insideUnitCircle", &RandomHelper::inside_unit_circle},
        {"UnityEngine.Random::get_insideUnitCircle_Injected", &RandomHelper::inside_unit_circle},
        {"UnityEngine.Random::get_insideUnitSphere", &RandomHelper::inside_unit_sphere},
        {"UnityEngine.Random::get_insideUnitSphere_Injected", &RandomHelper::inside_unit_sphere},
        {"UnityEngine.Random::get_onUnitSphere", &RandomHelper::on_unit_sphere},
        {"UnityEngine.Random::get_onUnitSphere_Injected", &RandomHelper::on_unit_sphere},
        {"UnityEngine.Random::get_rotation", &RandomHelper::rotation},
        {"UnityEngine.Random::get_rotation_Injected", &RandomHelper::rotation},
        {"UnityEngine.Random::get_rotationUniform", &RandomHelper::rotation},
        {"UnityEngine.Random::get_rotationUniform_Injected", &RandomHelper::rotation},
        {"UnityEngine.Random::Range",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (!out_res || argc < 2) return PROSCENIA_SCRIPT_OK;
             const uint32_t r = RandomHelper::next_u32();
             const float t = static_cast<float>(r & 0x00FFFFFFu) / 16777216.0f;
             if (argv[0].kind == PROSCENIA_VAL_F32 || argv[1].kind == PROSCENIA_VAL_F32) {
                 const float lo = (argv[0].kind == PROSCENIA_VAL_F32)
                                      ? argv[0].as.f32
                                      : static_cast<float>(argv[0].as.i32);
                 const float hi = (argv[1].kind == PROSCENIA_VAL_F32)
                                      ? argv[1].as.f32
                                      : static_cast<float>(argv[1].as.i32);
                 out_res->kind = PROSCENIA_VAL_F32;
                 out_res->as.f32 = lo + (hi - lo) * t;
             } else {
                 const int32_t lo = argv[0].as.i32;
                 const int32_t hi = argv[1].as.i32;
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = (hi > lo) ? (lo + static_cast<int32_t>(r % static_cast<uint32_t>(hi - lo))) : lo;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Random::RandomRangeInt",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             if (!out_res || argc < 2) return PROSCENIA_SCRIPT_OK;
             const uint32_t r = RandomHelper::next_u32();
             const int32_t lo = argv[0].as.i32;
             const int32_t hi = argv[1].as.i32;
             out_res->kind = PROSCENIA_VAL_I32;
             out_res->as.i32 =
                 (hi > lo) ? (lo + static_cast<int32_t>(r % static_cast<uint32_t>(hi - lo)))
                           : lo;
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Mathf::IsPowerOfTwo",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             const int32_t v = (argc >= 1) ? argv[0].as.i32 : 0;
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_BOOL;
                 out_res->as.b = (v > 0 && (v & (v - 1)) == 0) ? 1 : 0;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Mathf::ClosestPowerOfTwo",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             int32_t res = 1;
             if (argc >= 1 && argv[0].as.i32 > 1) {
                 const uint32_t val = static_cast<uint32_t>(argv[0].as.i32);
                 uint32_t next = val - 1u;
                 next |= next >> 1;
                 next |= next >> 2;
                 next |= next >> 4;
                 next |= next >> 8;
                 next |= next >> 16;
                 next += 1u;
                 const uint32_t prev = next >> 1;
                 res = static_cast<int32_t>((val - prev) <= (next - val) ? prev : next);
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = res;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Mathf::NextPowerOfTwo",
         [](void*, proscenia_script_host_t*, uint32_t argc, const proscenia_value_t* argv,
            proscenia_value_t* out_res, proscenia_error_buf_t*) -> proscenia_script_status_t {
             int32_t res = 0;
             if (argc >= 1 && argv[0].kind == PROSCENIA_VAL_I32 && argv[0].as.i32 > 0) {
                 uint32_t v = static_cast<uint32_t>(argv[0].as.i32) - 1u;
                 v |= v >> 1;
                 v |= v >> 2;
                 v |= v >> 4;
                 v |= v >> 8;
                 v |= v >> 16;
                 res = static_cast<int32_t>(v + 1u);
             }
             if (out_res) {
                 out_res->kind = PROSCENIA_VAL_I32;
                 out_res->as.i32 = res;
             }
             return PROSCENIA_SCRIPT_OK;
         }},
        {"UnityEngine.Display::RelativeMouseAtImpl", display_relative_mouse_at},
        {"UnityEngine.Display::GetRenderingExtImpl", display_get_ext},
        {"UnityEngine.Display::GetSystemExtImpl", display_get_ext},
        {"UnityEngine.Display::get_renderingWidth", display_get_w},
        {"UnityEngine.Display::get_renderingHeight", display_get_h},
        {"UnityEngine.Display::get_systemWidth", display_get_w},
        {"UnityEngine.Display::get_systemHeight", display_get_h},
        {"UnityEngine.Input::GetAxis", &LegacyInputOps::get_axis},
        {"UnityEngine.Input::GetAxisRaw", &LegacyInputOps::get_axis},
        {"UnityEngine.Input::GetButton", &LegacyInputOps::get_button},
        {"UnityEngine.Input::GetButtonDown", &LegacyInputOps::get_button_down},
        {"UnityEngine.Input::GetButtonUp", &LegacyInputOps::get_button_up},
        {"UnityEngine.Input::INTERNAL_get_mouseScrollDelta", legacy_scroll_delta},
        {"UnityEngine.Input::INTERNAL_get_mousePosition", legacy_mouse_pos},
        {"UnityEngine.Input::get_mousePosition_Injected", legacy_mouse_pos},
        {"UnityEngine.Input::get_mouseScrollDelta_Injected", legacy_scroll_delta},
        {"UnityEngine.Input::GetMouseButton", legacy_mouse_btn},
        {"UnityEngine.Input::GetMouseButtonDown", legacy_mouse_btn_down},
        {"UnityEngine.Input::GetMouseButtonUp", legacy_mouse_btn_up},
        {"UnityEngine.Input::GetKeyInt", legacy_key_held},
        {"UnityEngine.Input::GetKeyDownInt", legacy_key_down},
        {"UnityEngine.Input::GetKeyUpInt", legacy_key_up},
        {"UnityEngine.Input::GetKeyString", &LegacyInputOps::key_str_held},
        {"UnityEngine.Input::GetKeyDownString", &LegacyInputOps::key_str_down},
        {"UnityEngine.Input::GetKeyUpString", &LegacyInputOps::key_str_up},
        {"UnityEngine.Input::get_anyKey", legacy_any_key},
        {"UnityEngine.Input::get_anyKeyDown", legacy_any_key_down},
        {"UnityEngine.Input::get_compositionString_Injected", legacy_empty_span},
        {"UnityEngine.Input::get_inputString_Injected", legacy_empty_span},
        {"UnityEngine.Input::get_touchCount", legacy_touch_count},
        {"UnityEngine.Input::GetTouch_Injected", legacy_get_touch_injected},
        {"UnityEngine.Input::get_mousePresent", rt_true},
        {"UnityEngine.Input::get_touchSupported", legacy_touch_supported},
        {"UnityEngine.Input::get_multiTouchEnabled", app_get_is_editor},
        {"UnityEngine.Input::set_multiTouchEnabled", tr_noop},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButton", &LegacyInputOps::get_button},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButton_Injected",
         &LegacyInputOps::get_button},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButtonDown",
         &LegacyInputOps::get_button_down},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButtonDown_Injected",
         &LegacyInputOps::get_button_down},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButtonUp", &LegacyInputOps::get_button_up},
        {"UnityEngine.Internal.InputUnsafeUtility::GetButtonUp_Injected",
         &LegacyInputOps::get_button_up},
        {"UnityEngine.Internal.InputUnsafeUtility::GetAxis", &LegacyInputOps::get_axis},
        {"UnityEngine.Internal.InputUnsafeUtility::GetAxis_Injected", &LegacyInputOps::get_axis},
        {"UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw", &LegacyInputOps::get_axis},
        {"UnityEngine.Internal.InputUnsafeUtility::GetAxisRaw_Injected",
         &LegacyInputOps::get_axis},
    };
    for (const auto& b : bindings) {
        out.add(b.sig, b.fn);
    }
}

} // namespace proscenia
