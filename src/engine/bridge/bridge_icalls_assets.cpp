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

void UnityObjectBridge::append_icalls_assets(IcallBindingList& out) {
    struct AbLoadOps {
        static proscenia_vm_object_t load_or_reuse(UnityObjectBridge* self,
                                                   proscenia_script_host_t* h,
                                                   const std::string& raw_path,
                                                   proscenia_error_buf_t* out_err) {
            if (!self || !h || raw_path.empty()) return PROSCENIA_VM_HANDLE_NULL;
            std::string norm = raw_path;
            std::replace(norm.begin(), norm.end(), '\\', '/');
            if (h->vtable && h->vtable->resolve_handle) {
                for (const auto& [ab_nat, ab] : self->asset_bundles_) {
                    if (!ab_nat || ab_nat->destroyed || !ab || ab->path != norm ||
                        ab_nat->gc_handle == PROSCENIA_VM_HANDLE_NULL) {
                        continue;
                    }
                    proscenia_vm_object_t existing = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->resolve_handle(h, ab_nat->gc_handle, &existing) ==
                            PROSCENIA_SCRIPT_OK &&
                        existing != PROSCENIA_VM_HANDLE_NULL) {
                        return existing;
                    }
                }
            }
            return self->load_asset_bundle_from_file(h, raw_path, out_err);
        }
    };
    auto ab_load_from_file = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) {
            return PROSCENIA_SCRIPT_OK;
        }
        const std::string path = uwr_read_span_or_str(argv[0]);
        proscenia_vm_object_t ab_obj = AbLoadOps::load_or_reuse(self, h, path, out_err);
        if (out_res) out_res->as.obj = ab_obj;
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_from_file_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        const std::string path = uwr_read_span_or_str(argv[0]);
        proscenia_vm_object_t ab_obj = AbLoadOps::load_or_reuse(self, h, path, out_err);
        if (ab_obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr) {
            proscenia_value_t ov{};
            ov.kind = PROSCENIA_VAL_OBJECT;
            ov.as.obj = ab_obj;
            if (const auto* nat = self->find_native(extract_native_ptr(h, ov));
                nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &p) == PROSCENIA_SCRIPT_OK &&
                    out_res) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_from_file_async_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                                          proscenia_error_buf_t* out_err)
        -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        const std::string path = uwr_read_span_or_str(argv[0]);
        proscenia_vm_object_t ab_obj = AbLoadOps::load_or_reuse(self, h, path, out_err);
        NativeAssetObject* op_nat =
            self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0, "AssetBundleCreateRequest");
        if (ab_obj != PROSCENIA_VM_HANDLE_NULL && h->vtable->retain_handle) {
            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->retain_handle(h, ab_obj, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                gh != PROSCENIA_VM_HANDLE_NULL) {
                self->ab_request_assets_.emplace(op_nat, std::vector<proscenia_vm_gc_handle_t>{gh});
            }
        }
        if (out_res) out_res->as.ptr = op_nat;
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_asset = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return PROSCENIA_SCRIPT_OK;
        const std::string name = uwr_read_span_or_str(argv[1]);
        const proscenia_vm_object_t req_type =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT) ? argv[2].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_object_t res = self->load_asset_from_bundle(h, ab, name, req_type, out_err);
        if (out_res) out_res->as.obj = res;
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_asset_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return PROSCENIA_SCRIPT_OK;
        const std::string name = uwr_read_span_or_str(argv[1]);
        const proscenia_vm_object_t req_type =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT) ? argv[2].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_object_t res = self->load_asset_from_bundle(h, ab, name, req_type, out_err);
        if (res != PROSCENIA_VM_HANDLE_NULL && h->vtable->get_gc_handle_intptr) {
            proscenia_value_t ov{};
            ov.kind = PROSCENIA_VAL_OBJECT;
            ov.as.obj = res;
            if (const auto* nat = self->find_native(extract_native_ptr(h, ov));
                nat && nat->gc_handle != PROSCENIA_VM_HANDLE_NULL) {
                void* p = nullptr;
                if (h->vtable->get_gc_handle_intptr(h, nat->gc_handle, &p) == PROSCENIA_SCRIPT_OK &&
                    out_res) {
                    out_res->as.ptr = p;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct AbOps {
        static proscenia_script_status_t make_object_array(
            proscenia_script_host_t* h, UnityObjectBridge* self,
            const std::vector<proscenia_vm_object_t>& objs, proscenia_value_t* out_res,
            proscenia_error_buf_t* out_err) {
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_OBJECT;
                out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
            }
            if (!self || !h || !h->vtable->create_object_array) return PROSCENIA_SCRIPT_OK;
            proscenia_vm_class_t obj_cls =
                self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine", "Object");
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object_array(h, obj_cls, objs.empty() ? nullptr : objs.data(),
                                               objs.size(), &arr, out_err) == PROSCENIA_SCRIPT_OK &&
                out_res) {
                out_res->as.obj = arr;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        static std::vector<proscenia_vm_object_t> collect_assets(
            UnityObjectBridge* self, proscenia_script_host_t* h, const NativeAssetObject* ab,
            const std::string& name, proscenia_vm_object_t req_type, bool all_when_empty,
            proscenia_error_buf_t* out_err) {
            std::vector<proscenia_vm_object_t> out;
            if (!self || !h || !ab) return out;
            if (all_when_empty && name.empty()) {
                if (auto it = self->asset_bundles_.find(ab);
                    it != self->asset_bundles_.end() && it->second && it->second->loaded_sf &&
                    !it->second->container.empty()) {
                    std::unordered_set<int64_t> seen;
                    for (const auto& [k, pp] : it->second->container) {
                        if (pp.file_id != 0) continue;
                        if (!seen.insert(pp.path_id).second) continue;
                        proscenia_vm_object_t obj = self->load_asset_from_bundle_by_id(
                            h, ab, pp.path_id, k, req_type, out_err);
                        if (obj != PROSCENIA_VM_HANDLE_NULL) out.push_back(obj);
                    }
                    return out;
                }
            }
            proscenia_vm_object_t single =
                self->load_asset_from_bundle(h, ab, name, req_type, out_err);
            if (single != PROSCENIA_VM_HANDLE_NULL) out.push_back(single);
            return out;
        }
        static void make_request(UnityObjectBridge* self, proscenia_script_host_t* h,
                                 const std::vector<proscenia_vm_object_t>& loaded_objs,
                                 proscenia_value_t* out_res, proscenia_error_buf_t* out_err) {
            proscenia_vm_class_t cls_req = self->resolve_class(
                h, "UnityEngine.AssetBundleModule", "UnityEngine", "AssetBundleRequest");
            if (cls_req == PROSCENIA_VM_HANDLE_NULL) return;
            proscenia_vm_object_t req_obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_object(h, cls_req, &req_obj, out_err) == PROSCENIA_SCRIPT_OK &&
                req_obj != PROSCENIA_VM_HANDLE_NULL) {
                NativeAssetObject* rnat = self->attach_native(h, req_obj, 0, "AssetBundleRequest");
                if (h->vtable->set_field_ptr) {
                    (void)h->vtable->set_field_ptr(h, req_obj, "m_Ptr", rnat);
                }
                if (!loaded_objs.empty() && h->vtable->retain_handle) {
                    std::vector<proscenia_vm_gc_handle_t> ghs;
                    ghs.reserve(loaded_objs.size());
                    for (auto loaded : loaded_objs) {
                        if (loaded == PROSCENIA_VM_HANDLE_NULL) continue;
                        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                        if (h->vtable->retain_handle(h, loaded, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                            gh != PROSCENIA_VM_HANDLE_NULL) {
                            ghs.push_back(gh);
                        }
                    }
                    if (!ghs.empty()) {
                        self->ab_request_assets_.emplace(rnat, std::move(ghs));
                    }
                }
                if (out_res) out_res->as.obj = req_obj;
            }
        }
        static void make_request_ptr(UnityObjectBridge* self, proscenia_script_host_t* h,
                                     const std::vector<proscenia_vm_object_t>& loaded_objs,
                                     proscenia_value_t* out_res) {
            NativeAssetObject* rnat =
                self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0, "AssetBundleRequest");
            if (!loaded_objs.empty() && h->vtable->retain_handle) {
                std::vector<proscenia_vm_gc_handle_t> ghs;
                ghs.reserve(loaded_objs.size());
                for (auto loaded : loaded_objs) {
                    if (loaded == PROSCENIA_VM_HANDLE_NULL) continue;
                    proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                    if (h->vtable->retain_handle(h, loaded, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                        gh != PROSCENIA_VM_HANDLE_NULL) {
                        ghs.push_back(gh);
                    }
                }
                if (!ghs.empty()) {
                    self->ab_request_assets_.emplace(rnat, std::move(ghs));
                }
            }
            if (out_res) {
                out_res->kind = PROSCENIA_VAL_PTR;
                out_res->as.ptr = rnat;
            }
        }
    };
    auto ab_load_asset_async_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                      const proscenia_value_t* argv, proscenia_value_t* out_res,
                                      proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return PROSCENIA_SCRIPT_OK;
        const std::string name = uwr_read_span_or_str(argv[1]);
        const proscenia_vm_object_t req_type =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT) ? argv[2].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        std::vector<proscenia_vm_object_t> objs;
        proscenia_vm_object_t loaded =
            self->load_asset_from_bundle(h, ab, name, req_type, out_err);
        if (loaded != PROSCENIA_VM_HANDLE_NULL) objs.push_back(loaded);
        AbOps::make_request_ptr(self, h, objs, out_res);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_sub_assets_async_inj =
        [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t* out_res, proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) return PROSCENIA_SCRIPT_OK;
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return PROSCENIA_SCRIPT_OK;
        const std::string name = uwr_read_span_or_str(argv[1]);
        const proscenia_vm_object_t req_type =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT) ? argv[2].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        auto objs = AbOps::collect_assets(self, h, ab, name, req_type, true, out_err);
        AbOps::make_request_ptr(self, h, objs, out_res);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_all_assets_async_inj =
        [](void* ud, proscenia_script_host_t* h, uint32_t argc, const proscenia_value_t* argv,
           proscenia_value_t* out_res, proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return PROSCENIA_SCRIPT_OK;
        const proscenia_vm_object_t req_type =
            (argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        auto objs = AbOps::collect_assets(self, h, ab, {}, req_type, true, out_err);
        AbOps::make_request_ptr(self, h, objs, out_res);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_unload = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                        const proscenia_value_t* argv, proscenia_value_t*,
                        proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) return PROSCENIA_SCRIPT_OK;
        auto* ab = self->find_native_mut(extract_native_ptr(h, argv[0]));
        const bool unload_all =
            (argc >= 2) ? ((argv[1].kind == PROSCENIA_VAL_BOOL) ? (argv[1].as.b != 0)
                                                                : (argv[1].as.i32 != 0))
                        : false;
        if (ab) {
            self->unload_asset_bundle(h, ab, unload_all);
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_unload_async_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            auto* ab = self->find_native_mut(extract_native_ptr(h, argv[0]));
            const bool unload_all =
                (argc >= 2) ? ((argv[1].kind == PROSCENIA_VAL_BOOL) ? (argv[1].as.b != 0)
                                                                    : (argv[1].as.i32 != 0))
                            : false;
            if (ab) {
                self->unload_asset_bundle(h, ab, unload_all);
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr =
                (self && h)
                    ? self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0, "AssetBundleUnloadOperation")
                    : nullptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_req_get_result_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->get_gc_handle_intptr) return PROSCENIA_SCRIPT_OK;
        const auto* rnat = self->find_native(uwr_extract_ptr(h, argv[0]));
        if (!rnat) return PROSCENIA_SCRIPT_OK;
        if (auto it = self->ab_request_assets_.find(rnat);
            it != self->ab_request_assets_.end() && !it->second.empty() &&
            it->second.front() != PROSCENIA_VM_HANDLE_NULL) {
            void* p = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, it->second.front(), &p) == PROSCENIA_SCRIPT_OK &&
                out_res) {
                out_res->as.ptr = p;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_asset_async = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || !h->vtable->create_object) return PROSCENIA_SCRIPT_OK;
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return PROSCENIA_SCRIPT_OK;
        const std::string name = uwr_read_span_or_str(argv[1]);
        const proscenia_vm_object_t req_type =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT) ? argv[2].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        std::vector<proscenia_vm_object_t> objs;
        proscenia_vm_object_t loaded =
            self->load_asset_from_bundle(h, ab, name, req_type, out_err);
        if (loaded != PROSCENIA_VM_HANDLE_NULL) objs.push_back(loaded);
        AbOps::make_request(self, h, objs, out_res, out_err);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_sub_assets = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2) {
            return AbOps::make_object_array(h, self, {}, out_res, out_err);
        }
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return AbOps::make_object_array(h, self, {}, out_res, out_err);
        const std::string name = uwr_read_span_or_str(argv[1]);
        const proscenia_vm_object_t req_type =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT) ? argv[2].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        auto objs = AbOps::collect_assets(self, h, ab, name, req_type, true, out_err);
        return AbOps::make_object_array(h, self, objs, out_res, out_err);
    };
    auto ab_load_sub_assets_async = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t* out_err)
        -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 2 || !h->vtable->create_object) return PROSCENIA_SCRIPT_OK;
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return PROSCENIA_SCRIPT_OK;
        const std::string name = uwr_read_span_or_str(argv[1]);
        const proscenia_vm_object_t req_type =
            (argc >= 3 && argv[2].kind == PROSCENIA_VAL_OBJECT) ? argv[2].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        auto objs = AbOps::collect_assets(self, h, ab, name, req_type, true, out_err);
        AbOps::make_request(self, h, objs, out_res, out_err);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_load_all_assets = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                 const proscenia_value_t* argv, proscenia_value_t* out_res,
                                 proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1) {
            return AbOps::make_object_array(h, self, {}, out_res, out_err);
        }
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return AbOps::make_object_array(h, self, {}, out_res, out_err);
        const proscenia_vm_object_t req_type =
            (argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        auto objs = AbOps::collect_assets(self, h, ab, {}, req_type, true, out_err);
        return AbOps::make_object_array(h, self, objs, out_res, out_err);
    };
    auto ab_load_all_assets_async = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                       const proscenia_value_t* argv, proscenia_value_t* out_res,
                                       proscenia_error_buf_t* out_err)
        -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->create_object) return PROSCENIA_SCRIPT_OK;
        const auto* ab = self->find_native(extract_native_ptr(h, argv[0]));
        if (!ab) return PROSCENIA_SCRIPT_OK;
        const proscenia_vm_object_t req_type =
            (argc >= 2 && argv[1].kind == PROSCENIA_VAL_OBJECT) ? argv[1].as.obj
                                                                : PROSCENIA_VM_HANDLE_NULL;
        auto objs = AbOps::collect_assets(self, h, ab, {}, req_type, true, out_err);
        AbOps::make_request(self, h, objs, out_res, out_err);
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_req_get_result = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || !h || argc < 1 || !h->vtable->resolve_handle) return PROSCENIA_SCRIPT_OK;
        const auto* rnat = self->find_native(uwr_extract_ptr(h, argv[0]));
        if (!rnat) return PROSCENIA_SCRIPT_OK;
        if (auto it = self->ab_request_assets_.find(rnat);
            it != self->ab_request_assets_.end() && !it->second.empty() &&
            it->second.front() != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->resolve_handle(h, it->second.front(), &obj) == PROSCENIA_SCRIPT_OK &&
                out_res) {
                out_res->as.obj = obj;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto ab_req_get_all = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        std::vector<proscenia_vm_object_t> items;
        if (self && h && argc >= 1 && h->vtable->resolve_handle) {
            if (const auto* rnat = self->find_native(uwr_extract_ptr(h, argv[0]))) {
                if (auto it = self->ab_request_assets_.find(rnat);
                    it != self->ab_request_assets_.end()) {
                    for (auto gh : it->second) {
                        if (gh == PROSCENIA_VM_HANDLE_NULL) continue;
                        proscenia_vm_object_t item = PROSCENIA_VM_HANDLE_NULL;
                        if (h->vtable->resolve_handle(h, gh, &item) == PROSCENIA_SCRIPT_OK &&
                            item != PROSCENIA_VM_HANDLE_NULL) {
                            items.push_back(item);
                        }
                    }
                }
            }
        }
        return AbOps::make_object_array(h, self, items, out_res, out_err);
    };
    auto ab_get_all_names = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        std::vector<std::string> names;
        if (self && h && argc >= 1) {
            if (const auto* ab = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->asset_bundles_.find(ab); it != self->asset_bundles_.end()) {
                    for (const auto& [k, pp] : it->second->container) {
                        (void)pp;
                        names.push_back(k);
                    }
                }
            }
        }
        return ab_make_str_array(h, names, out_res, out_err);
    };
    auto abm_get_all_bundles = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            if (const auto* mn = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->asset_bundle_manifests_.find(mn);
                    it != self->asset_bundle_manifests_.end()) {
                    return ab_make_str_array(h, it->second->all_names, out_res, out_err);
                }
            }
        }
        return ab_make_str_array(h, {}, out_res, out_err);
    };
    auto abm_get_variants = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && h && argc >= 1) {
            if (const auto* mn = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->asset_bundle_manifests_.find(mn);
                    it != self->asset_bundle_manifests_.end()) {
                    return ab_make_str_array(h, it->second->variant_names, out_res, out_err);
                }
            }
        }
        return ab_make_str_array(h, {}, out_res, out_err);
    };
    auto abm_get_direct_deps = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                  const proscenia_value_t* argv, proscenia_value_t* out_res,
                                  proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        std::vector<std::string> out;
        if (self && h && argc >= 2) {
            if (const auto* mn = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->asset_bundle_manifests_.find(mn);
                    it != self->asset_bundle_manifests_.end()) {
                    const std::string key = ab_lower_ascii(uwr_read_span_or_str(argv[1]));
                    if (auto iit = it->second->id_by_name.find(key);
                        iit != it->second->id_by_name.end()) {
                        if (auto dit = it->second->deps_by_id.find(iit->second);
                            dit != it->second->deps_by_id.end()) {
                            for (int32_t did : dit->second) {
                                if (auto nit = it->second->name_by_id.find(did);
                                    nit != it->second->name_by_id.end()) {
                                    out.push_back(nit->second);
                                }
                            }
                        }
                    }
                }
            }
        }
        return ab_make_str_array(h, out, out_res, out_err);
    };
    auto abm_get_all_deps = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        std::vector<std::string> out;
        if (self && h && argc >= 2) {
            if (const auto* mn = self->find_native(extract_native_ptr(h, argv[0]))) {
                if (auto it = self->asset_bundle_manifests_.find(mn);
                    it != self->asset_bundle_manifests_.end()) {
                    const std::string key = ab_lower_ascii(uwr_read_span_or_str(argv[1]));
                    if (auto iit = it->second->id_by_name.find(key);
                        iit != it->second->id_by_name.end()) {
                        std::unordered_set<int32_t> seen;
                        std::vector<int32_t> queue{iit->second};
                        seen.insert(iit->second);
                        for (size_t qi = 0; qi < queue.size(); ++qi) {
                            const int32_t cur = queue[qi];
                            if (auto dit = it->second->deps_by_id.find(cur);
                                dit != it->second->deps_by_id.end()) {
                                for (int32_t did : dit->second) {
                                    if (seen.insert(did).second) {
                                        queue.push_back(did);
                                        if (auto nit = it->second->name_by_id.find(did);
                                            nit != it->second->name_by_id.end()) {
                                            out.push_back(nit->second);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        return ab_make_str_array(h, out, out_res, out_err);
    };
    auto abm_get_hash = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t*,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (argc >= 3 && argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr) {
            std::memset(argv[2].as.ptr, 0, 16u);
            auto* self = static_cast<UnityObjectBridge*>(ud);
            if (self && h) {
                if (const auto* mn = self->find_native(extract_native_ptr(h, argv[0]))) {
                    if (auto it = self->asset_bundle_manifests_.find(mn);
                        it != self->asset_bundle_manifests_.end()) {
                        const std::string key = ab_lower_ascii(uwr_read_span_or_str(argv[1]));
                        if (auto iit = it->second->id_by_name.find(key);
                            iit != it->second->id_by_name.end()) {
                            if (auto hit = it->second->hash_by_id.find(iit->second);
                                hit != it->second->hash_by_id.end()) {
                                std::memcpy(argv[2].as.ptr, hit->second.data(), 16u);
                            }
                        }
                    }
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_create = [](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                         proscenia_value_t* out_res,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self) return PROSCENIA_SCRIPT_OK;
        auto st = std::make_unique<UnityObjectBridge::WebRequestState>();
        void* key = st.get();
        self->web_request_by_ptr_.emplace(key, st.get());
        self->web_requests_.push_back(std::move(st));
        if (out_res) out_res->as.ptr = key;
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_create_buf = [](void* ud, proscenia_script_host_t*, uint32_t,
                                const proscenia_value_t*, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self) return PROSCENIA_SCRIPT_OK;
        auto dh = std::make_unique<UnityObjectBridge::DownloadHandlerState>();
        void* key = dh.get();
        self->download_handler_by_ptr_.emplace(key, dh.get());
        self->download_handlers_.push_back(std::move(dh));
        if (out_res) out_res->as.ptr = key;
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_create_ab = [](void* ud, proscenia_script_host_t*, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t*) -> proscenia_script_status_t {
        // Public Unity API: DownloadHandlerAssetBundle.Create / CreateCached.
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        if (!self) return PROSCENIA_SCRIPT_OK;
        auto dh = std::make_unique<UnityObjectBridge::DownloadHandlerState>();
        dh->is_asset_bundle = true;
        if (argc >= 2) {
            dh->bundle_url = uwr_read_span_or_str(argv[1]);
        }
        void* key = dh.get();
        self->download_handler_by_ptr_.emplace(key, dh.get());
        self->download_handlers_.push_back(std::move(dh));
        if (out_res) out_res->as.ptr = key;
        return PROSCENIA_SCRIPT_OK;
    };
    struct UwrDhAbOps {
        static UnityObjectBridge::DownloadHandlerState* resolve_ab_dh(
            UnityObjectBridge* self, proscenia_script_host_t* h, uint32_t argc,
            const proscenia_value_t* argv, proscenia_error_buf_t* out_err,
            proscenia_vm_object_t* out_obj) {
            if (out_obj) *out_obj = PROSCENIA_VM_HANDLE_NULL;
            if (!self || !h || argc < 1) return nullptr;
            void* raw = uwr_extract_ptr(h, argv[0]);
            auto it = raw ? self->download_handler_by_ptr_.find(raw)
                          : self->download_handler_by_ptr_.end();
            if (it == self->download_handler_by_ptr_.end() || !it->second ||
                !it->second->is_asset_bundle) {
                return nullptr;
            }
            auto* dh = it->second;
            if (dh->asset_bundle_gc != PROSCENIA_VM_HANDLE_NULL && h->vtable &&
                h->vtable->resolve_handle) {
                proscenia_vm_object_t cached = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->resolve_handle(h, dh->asset_bundle_gc, &cached) ==
                        PROSCENIA_SCRIPT_OK &&
                    cached != PROSCENIA_VM_HANDLE_NULL) {
                    if (out_obj) *out_obj = cached;
                    return dh;
                }
            }
            if (!dh->bundle_path.empty()) {
                proscenia_vm_object_t ab_obj =
                    AbLoadOps::load_or_reuse(self, h, dh->bundle_path, out_err);
                if (ab_obj != PROSCENIA_VM_HANDLE_NULL) {
                    if (h->vtable && h->vtable->retain_handle) {
                        proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                        if (h->vtable->retain_handle(h, ab_obj, 0, &gh) == PROSCENIA_SCRIPT_OK &&
                            gh != PROSCENIA_VM_HANDLE_NULL) {
                            dh->asset_bundle_gc = gh;
                        }
                    }
                    if (out_obj) *out_obj = ab_obj;
                }
            }
            return dh;
        }
    };
    auto uwr_dh_get_ab = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        proscenia_vm_object_t ab_obj = PROSCENIA_VM_HANDLE_NULL;
        (void)UwrDhAbOps::resolve_ab_dh(self, h, argc, argv, out_err, &ab_obj);
        if (out_res) out_res->as.obj = ab_obj;
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_get_ab_inj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr = nullptr;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        auto* dh = UwrDhAbOps::resolve_ab_dh(self, h, argc, argv, out_err, nullptr);
        if (dh && dh->asset_bundle_gc != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
            h->vtable->get_gc_handle_intptr && out_res) {
            void* gc_ptr = nullptr;
            if (h->vtable->get_gc_handle_intptr(h, dh->asset_bundle_gc, &gc_ptr) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.ptr = gc_ptr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_get_auto_load = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t* out_res,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool val = false;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->download_handler_by_ptr_.find(raw);
                raw && it != self->download_handler_by_ptr_.end() && it->second) {
                val = it->second->auto_load_asset_bundle;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = val ? 1u : 0u;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_set_auto_load = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                   const proscenia_value_t* argv, proscenia_value_t*,
                                   proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (self && argc >= 2) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->download_handler_by_ptr_.find(raw);
                raw && it != self->download_handler_by_ptr_.end() && it->second) {
                it->second->auto_load_asset_bundle = (argv[1].as.b != 0);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_get_is_complete = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                     const proscenia_value_t* argv, proscenia_value_t* out_res,
                                     proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        bool done = true;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->download_handler_by_ptr_.find(raw);
                raw && it != self->download_handler_by_ptr_.end() && it->second) {
                done = !it->second->is_asset_bundle || it->second->is_complete;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = done ? 1u : 0u;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_set_url = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0; // UnityWebRequestError.OK
        }
        if (self && argc >= 2) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                it->second->url = uwr_read_span_or_str(argv[1]);
                it->second->url_u16 = utf8_to_utf16_basic(it->second->url);
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_get_url = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        UnityObjectBridge::WebRequestState* req = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                req = it->second;
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
            if (req) {
                span->begin = req->url_u16.data();
                span->length = static_cast<int32_t>(req->url_u16.size());
            } else {
                span->begin = nullptr;
                span->length = 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        return return_managed_u16_str(h, req ? req->url_u16 : std::u16string{}, out_res, out_err);
    };
    auto uwr_set_dh = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t* out_res,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        if (self && argc >= 2) {
            void* raw_r = uwr_extract_ptr(h, argv[0]);
            void* raw_d = uwr_extract_ptr(h, argv[1]);
            auto itr = raw_r ? self->web_request_by_ptr_.find(raw_r)
                             : self->web_request_by_ptr_.end();
            auto itd = raw_d ? self->download_handler_by_ptr_.find(raw_d)
                             : self->download_handler_by_ptr_.end();
            if (itr != self->web_request_by_ptr_.end() &&
                itd != self->download_handler_by_ptr_.end()) {
                itr->second->download_handler = itd->second;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_set_method = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        if (self && argc >= 2) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                if (argv[1].kind == PROSCENIA_VAL_I32) {
                    it->second->method = (argv[1].as.i32 == 1) ? "POST" : "GET";
                } else {
                    it->second->method = uwr_read_span_or_str(argv[1]);
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    struct UwrBeginOps {
        static void execute(UnityObjectBridge* self, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_error_buf_t* out_err) {
            if (!self || argc < 1) return;
            void* raw = uwr_extract_ptr(h, argv[0]);
            auto it = raw ? self->web_request_by_ptr_.find(raw) : self->web_request_by_ptr_.end();
            if (it == self->web_request_by_ptr_.end()) return;
            auto* req = it->second;
            req->started = true;
            req->body.clear();
            req->downloaded_bytes = 0;
            const std::string& effective_url =
                (!req->url.empty() || !req->download_handler) ? req->url
                                                              : req->download_handler->bundle_url;
            const auto local = uwr_decode_url_path(effective_url);
            if (!local.has_value()) {
                req->response_code = 0;
                req->result = 2; // ConnectionError
                req->error = "Non-local UnityWebRequest unsupported";
            } else if (req->download_handler && req->download_handler->is_asset_bundle) {
                std::error_code ec;
                if (!std::filesystem::is_regular_file(*local, ec)) {
                    req->response_code = 404;
                    req->result = 3; // ProtocolError
                    req->error = "File not found: " + *local;
                } else {
                    const uint64_t fsz = std::filesystem::file_size(*local, ec);
                    req->downloaded_bytes = ec ? 0u : fsz;
                    req->download_handler->bundle_path = *local;
                    req->download_handler->is_complete = true;
                    proscenia_vm_object_t ab_obj =
                        AbLoadOps::load_or_reuse(self, h, *local, out_err);
                    if (ab_obj != PROSCENIA_VM_HANDLE_NULL) {
                        if (h && h->vtable && h->vtable->retain_handle) {
                            if (req->download_handler->asset_bundle_gc !=
                                    PROSCENIA_VM_HANDLE_NULL &&
                                h->vtable->release_handle) {
                                h->vtable->release_handle(h,
                                                          req->download_handler->asset_bundle_gc);
                                req->download_handler->asset_bundle_gc = PROSCENIA_VM_HANDLE_NULL;
                            }
                            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                            if (h->vtable->retain_handle(h, ab_obj, 0, &gh) ==
                                    PROSCENIA_SCRIPT_OK &&
                                gh != PROSCENIA_VM_HANDLE_NULL) {
                                req->download_handler->asset_bundle_gc = gh;
                            }
                        }
                        req->response_code = 200;
                        req->result = 1; // Success
                        req->error.clear();
                    } else {
                        req->response_code = 200;
                        req->result = 4; // DataProcessingError
                        req->error = "Failed to load AssetBundle: " + *local;
                    }
                }
            } else {
                std::ifstream ifs(*local, std::ios::binary | std::ios::ate);
                if (!ifs.is_open()) {
                    req->response_code = 404;
                    req->result = 3; // ProtocolError
                    req->error = "File not found: " + *local;
                } else {
                    const std::streampos end_pos = ifs.tellg();
                    constexpr std::streamoff kMaxBytes = 64 * 1024 * 1024;
                    if (end_pos >= 0 && end_pos <= kMaxBytes) {
                        const size_t sz = static_cast<size_t>(end_pos);
                        req->body.resize(sz);
                        ifs.seekg(0, std::ios::beg);
                        if (sz > 0) {
                            ifs.read(reinterpret_cast<char*>(req->body.data()),
                                     static_cast<std::streamsize>(sz));
                        }
                        req->downloaded_bytes = sz;
                        req->response_code = 200;
                        req->result = 1; // Success
                        req->error.clear();
                        if (req->download_handler) {
                            req->download_handler->is_complete = true;
                            req->download_handler->bytes = req->body;
                            req->download_handler->text_u16 = utf8_to_utf16_basic(
                                std::string(reinterpret_cast<const char*>(req->body.data()),
                                            req->body.size()));
                        }
                    } else {
                        req->response_code = 413;
                        req->result = 4; // DataProcessingError
                        req->error = "File exceeds 64 MiB limit";
                    }
                }
            }
            req->error_u16 = utf8_to_utf16_basic(req->error);
            req->done = true;
            log_message(LogLevel::Info,
                        "[UWR] " + req->method + " " + effective_url + " -> code=" +
                            std::to_string(req->response_code) +
                            " bytes=" + std::to_string(req->downloaded_bytes));
        }
    };
    auto uwr_begin_obj = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        auto* self = static_cast<UnityObjectBridge*>(ud);
        UwrBeginOps::execute(self, h, argc, argv, out_err);
        if (self && h && h->vtable && h->vtable->create_object && out_res) {
            proscenia_vm_class_t cls_op = self->resolve_class(
                h, "UnityEngine.UnityWebRequestModule", "UnityEngine.Networking",
                "UnityWebRequestAsyncOperation");
            if (cls_op == PROSCENIA_VM_HANDLE_NULL) {
                cls_op = self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine.Networking",
                                             "UnityWebRequestAsyncOperation");
            }
            if (cls_op == PROSCENIA_VM_HANDLE_NULL) {
                cls_op = self->resolve_class(h, "UnityEngine", "UnityEngine.Networking",
                                             "UnityWebRequestAsyncOperation");
            }
            if (cls_op == PROSCENIA_VM_HANDLE_NULL) {
                cls_op = self->resolve_class(h, "UnityEngine.CoreModule", "UnityEngine",
                                             "AsyncOperation");
            }
            if (cls_op != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_object_t op_obj = PROSCENIA_VM_HANDLE_NULL;
                if (h->vtable->create_object(h, cls_op, &op_obj, out_err) == PROSCENIA_SCRIPT_OK &&
                    op_obj != PROSCENIA_VM_HANDLE_NULL) {
                    NativeAssetObject* op_nat =
                        self->attach_native(h, op_obj, 0, "UnityWebRequestAsyncOperation");
                    if (h->vtable->set_field_ptr) {
                        (void)h->vtable->set_field_ptr(h, op_obj, "m_Ptr", op_nat);
                    }
                    out_res->as.obj = op_obj;
                }
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_begin = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                        const proscenia_value_t* argv, proscenia_value_t* out_res,
                        proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        UwrBeginOps::execute(self, h, argc, argv, out_err);
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_PTR;
            out_res->as.ptr =
                (self && h) ? self->attach_native(h, PROSCENIA_VM_HANDLE_NULL, 0,
                                                  "UnityWebRequestAsyncOperation")
                            : nullptr;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_get_result = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t* out_res,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const UnityObjectBridge::WebRequestState* req = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                req = it->second;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = req ? req->result : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_get_code = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                           const proscenia_value_t* argv, proscenia_value_t* out_res,
                           proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const UnityObjectBridge::WebRequestState* req = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                req = it->second;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I64;
            out_res->as.i64 = req ? req->response_code : -1;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_get_error = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const UnityObjectBridge::WebRequestState* req = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                req = it->second;
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
            if (req && !req->error_u16.empty()) {
                span->begin = req->error_u16.data();
                span->length = static_cast<int32_t>(req->error_u16.size());
            } else {
                span->begin = nullptr;
                span->length = 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        return return_managed_u16_str(h, req ? req->error_u16 : std::u16string{}, out_res, out_err);
    };
    auto uwr_get_bytes = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const UnityObjectBridge::WebRequestState* req = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                req = it->second;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_U64;
            out_res->as.u64 = req ? req->downloaded_bytes : 0u;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_is_done = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t* out_res,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const UnityObjectBridge::WebRequestState* req = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                req = it->second;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (!req || req->done) ? 1u : 0u;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_is_modifiable = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const UnityObjectBridge::WebRequestState* req = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->web_request_by_ptr_.find(raw);
                raw && it != self->web_request_by_ptr_.end()) {
                req = it->second;
            }
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_BOOL;
            out_res->as.b = (req && !req->started) ? 1u : 0u;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_get_bytes = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                               const proscenia_value_t* argv, proscenia_value_t* out_res,
                               proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        UnityObjectBridge::DownloadHandlerState* dh = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->download_handler_by_ptr_.find(raw);
                raw && it != self->download_handler_by_ptr_.end()) {
                dh = it->second;
            }
        }
        // Unity 6000.x InternalGetByteArray_Injected fills `out BlittableArrayWrapper`.
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* arr = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
            if (dh && !dh->bytes.empty()) {
                arr->data = dh->bytes.data();
                arr->size = static_cast<int32_t>(dh->bytes.size());
                arr->update_flags = 0;
            } else {
                arr->data = nullptr;
                arr->size = 0;
                arr->update_flags = 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_OBJECT;
            out_res->as.obj = PROSCENIA_VM_HANDLE_NULL;
        }
        if (dh && h && h->vtable && h->vtable->create_byte_array && out_res) {
            proscenia_vm_object_t arr = PROSCENIA_VM_HANDLE_NULL;
            if (h->vtable->create_byte_array(h, dh->bytes.data(), dh->bytes.size(), &arr, out_err) ==
                PROSCENIA_SCRIPT_OK) {
                out_res->as.obj = arr;
            }
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_get_native = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t* out_res,
                                proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        UnityObjectBridge::DownloadHandlerState* dh = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->download_handler_by_ptr_.find(raw);
                raw && it != self->download_handler_by_ptr_.end()) {
                dh = it->second;
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* arr = static_cast<BlittableArrayWrapper*>(argv[1].as.ptr);
            if (dh) {
                arr->data = dh->bytes.data();
                arr->size = static_cast<int32_t>(dh->bytes.size());
                arr->update_flags = 0;
            } else {
                arr->data = nullptr;
                arr->size = 0;
                arr->update_flags = 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = dh ? static_cast<int32_t>(dh->bytes.size()) : 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_dh_get_text = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                              const proscenia_value_t* argv, proscenia_value_t* out_res,
                              proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        const UnityObjectBridge::DownloadHandlerState* dh = nullptr;
        if (self && argc >= 1) {
            void* raw = uwr_extract_ptr(h, argv[0]);
            if (auto it = self->download_handler_by_ptr_.find(raw);
                raw && it != self->download_handler_by_ptr_.end()) {
                dh = it->second;
            }
        }
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
            if (dh && !dh->text_u16.empty()) {
                span->begin = dh->text_u16.data();
                span->length = static_cast<int32_t>(dh->text_u16.size());
            } else {
                span->begin = nullptr;
                span->length = 0;
            }
            return PROSCENIA_SCRIPT_OK;
        }
        return return_managed_u16_str(h, dh ? dh->text_u16 : std::u16string{}, out_res, out_err);
    };
    auto uwr_ok_i32 = [](void*, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                         proscenia_value_t* out_res,
                         proscenia_error_buf_t*) -> proscenia_script_status_t {
        if (out_res) {
            out_res->kind = PROSCENIA_VAL_I32;
            out_res->as.i32 = 0;
        }
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_empty_str = [](void*, proscenia_script_host_t* h, uint32_t argc,
                            const proscenia_value_t* argv, proscenia_value_t* out_res,
                            proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
        if (argc >= 2 && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
            auto* span = static_cast<ManagedSpanWrapper*>(argv[1].as.ptr);
            span->begin = nullptr;
            span->length = 0;
            return PROSCENIA_SCRIPT_OK;
        }
        return return_managed_u16_str(h, {}, out_res, out_err);
    };

    auto uwr_dh_release = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                             const proscenia_value_t* argv, proscenia_value_t*,
                             proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* raw = uwr_extract_ptr(h, argv[0]);
        auto it = raw ? self->download_handler_by_ptr_.find(raw)
                      : self->download_handler_by_ptr_.end();
        if (it == self->download_handler_by_ptr_.end()) return PROSCENIA_SCRIPT_OK;
        UnityObjectBridge::DownloadHandlerState* dh = it->second;
        self->download_handler_by_ptr_.erase(it);
        if (dh) {
            if (dh->asset_bundle_gc != PROSCENIA_VM_HANDLE_NULL && h && h->vtable &&
                h->vtable->release_handle) {
                h->vtable->release_handle(h, dh->asset_bundle_gc);
                dh->asset_bundle_gc = PROSCENIA_VM_HANDLE_NULL;
            }
            for (auto& wr : self->web_requests_) {
                if (wr && wr->download_handler == dh) {
                    wr->download_handler = nullptr;
                }
            }
            std::vector<uint8_t>().swap(dh->bytes);
            std::u16string().swap(dh->text_u16);
        }
        self->download_handlers_.erase(
            std::remove_if(self->download_handlers_.begin(), self->download_handlers_.end(),
                           [dh](const auto& up) { return up.get() == dh; }),
            self->download_handlers_.end());
        return PROSCENIA_SCRIPT_OK;
    };
    auto uwr_release = [](void* ud, proscenia_script_host_t* h, uint32_t argc,
                          const proscenia_value_t* argv, proscenia_value_t*,
                          proscenia_error_buf_t*) -> proscenia_script_status_t {
        auto* self = static_cast<UnityObjectBridge*>(ud);
        if (!self || argc < 1) return PROSCENIA_SCRIPT_OK;
        void* raw = uwr_extract_ptr(h, argv[0]);
        auto it = raw ? self->web_request_by_ptr_.find(raw) : self->web_request_by_ptr_.end();
        if (it == self->web_request_by_ptr_.end()) return PROSCENIA_SCRIPT_OK;
        UnityObjectBridge::WebRequestState* req = it->second;
        self->web_request_by_ptr_.erase(it);
        if (req) {
            std::vector<uint8_t>().swap(req->body);
        }
        self->web_requests_.erase(
            std::remove_if(self->web_requests_.begin(), self->web_requests_.end(),
                           [req](const auto& up) { return up.get() == req; }),
            self->web_requests_.end());
        return PROSCENIA_SCRIPT_OK;
    };

    const struct { const char* sig; proscenia_icall_fn fn; } bindings[] = {
        {"UnityEngine.Networking.DownloadHandlerBuffer::Create", uwr_dh_create_buf},
        {"UnityEngine.Networking.DownloadHandlerBuffer::Create_Injected", uwr_dh_create_buf},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::Create", uwr_dh_create_ab},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::Create_Injected", uwr_dh_create_ab},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::CreateCached", uwr_dh_create_ab},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::CreateCached_Injected",
         uwr_dh_create_ab},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::GetAssetBundle", uwr_dh_get_ab},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::GetAssetBundle_Injected",
         uwr_dh_get_ab_inj},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::get_assetBundle", uwr_dh_get_ab},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::get_assetBundle_Injected",
         uwr_dh_get_ab_inj},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::get_autoLoadAssetBundle",
         uwr_dh_get_auto_load},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::get_autoLoadAssetBundle_Injected",
         uwr_dh_get_auto_load},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::set_autoLoadAssetBundle",
         uwr_dh_set_auto_load},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::set_autoLoadAssetBundle_Injected",
         uwr_dh_set_auto_load},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::get_isDownloadComplete",
         uwr_dh_get_is_complete},
        {"UnityEngine.Networking.DownloadHandlerAssetBundle::get_isDownloadComplete_Injected",
         uwr_dh_get_is_complete},
        {"UnityEngine.Networking.DownloadHandler::ReleaseFromScripting", uwr_dh_release},
        {"UnityEngine.Networking.DownloadHandler::ReleaseFromScripting_Injected", uwr_dh_release},
        {"UnityEngine.Networking.DownloadHandler::InternalGetByteArray", uwr_dh_get_bytes},
        {"UnityEngine.Networking.DownloadHandler::InternalGetByteArray_Injected", uwr_dh_get_bytes},
        {"UnityEngine.Networking.DownloadHandler::InternalGetNativeArray", uwr_dh_get_native},
        {"UnityEngine.Networking.DownloadHandler::GetNativeData", uwr_dh_get_native},
        {"UnityEngine.Networking.DownloadHandler::GetText", uwr_dh_get_text},
        {"UnityEngine.Networking.DownloadHandler::GetText_Injected", uwr_dh_get_text},
        {"UnityEngine.Networking.DownloadHandler::IsDone", rt_true},
        {"UnityEngine.Networking.DownloadHandler::IsDone_Injected", rt_true},
        {"UnityEngine.Networking.DownloadHandler::GetProgress", one_f32},
        {"UnityEngine.Networking.DownloadHandler::GetProgress_Injected", one_f32},
        {"UnityEngine.Networking.UnityWebRequest::Create", uwr_create},
        {"UnityEngine.Networking.UnityWebRequest::Release", uwr_release},
        {"UnityEngine.Networking.UnityWebRequest::ReleaseFromScripting", uwr_release},
        {"UnityEngine.Networking.UnityWebRequest::ReleaseFromScripting_Injected", uwr_release},
        {"UnityEngine.Networking.UnityWebRequest::InternalDestroy", uwr_release},
        {"UnityEngine.Networking.UnityWebRequest::InternalDestroy_Injected", uwr_release},
        {"UnityEngine.Networking.UnityWebRequest::Abort", tr_noop},
        {"UnityEngine.Networking.UnityWebRequest::Abort_Injected", tr_noop},
        {"UnityEngine.Networking.UnityWebRequest::SetUrl", uwr_set_url},
        {"UnityEngine.Networking.UnityWebRequest::SetUrl_Injected", uwr_set_url},
        {"UnityEngine.Networking.UnityWebRequest::GetUrl", uwr_get_url},
        {"UnityEngine.Networking.UnityWebRequest::GetUrl_Injected", uwr_get_url},
        {"UnityEngine.Networking.UnityWebRequest::SetMethod", uwr_set_method},
        {"UnityEngine.Networking.UnityWebRequest::SetMethod_Injected", uwr_set_method},
        {"UnityEngine.Networking.UnityWebRequest::SetCustomMethod", uwr_set_method},
        {"UnityEngine.Networking.UnityWebRequest::SetCustomMethod_Injected", uwr_set_method},
        {"UnityEngine.Networking.UnityWebRequest::SetDownloadHandler", uwr_set_dh},
        {"UnityEngine.Networking.UnityWebRequest::SetDownloadHandler_Injected", uwr_set_dh},
        {"UnityEngine.Networking.UnityWebRequest::SetUploadHandler", uwr_ok_i32},
        {"UnityEngine.Networking.UnityWebRequest::SetUploadHandler_Injected", uwr_ok_i32},
        {"UnityEngine.Networking.UnityWebRequest::InternalSetRequestHeader", uwr_ok_i32},
        {"UnityEngine.Networking.UnityWebRequest::InternalSetRequestHeader_Injected", uwr_ok_i32},
        {"UnityEngine.Networking.UnityWebRequest::SetTimeoutMsec", uwr_ok_i32},
        {"UnityEngine.Networking.UnityWebRequest::SetTimeoutMsec_Injected", uwr_ok_i32},
        {"UnityEngine.Networking.UnityWebRequest::SetRedirectLimitFromScripting", tr_noop},
        {"UnityEngine.Networking.UnityWebRequest::SetRedirectLimitFromScripting_Injected", tr_noop},
        {"UnityEngine.Networking.UnityWebRequest::BeginWebRequest", uwr_begin_obj},
        {"UnityEngine.Networking.UnityWebRequest::BeginWebRequest_Injected", uwr_begin},
        {"UnityEngine.Networking.UnityWebRequest::IsDone", uwr_is_done},
        {"UnityEngine.Networking.UnityWebRequest::IsDone_Injected", uwr_is_done},
        {"UnityEngine.Networking.UnityWebRequest::get_isDone", uwr_is_done},
        {"UnityEngine.Networking.UnityWebRequest::get_isDone_Injected", uwr_is_done},
        {"UnityEngine.Networking.UnityWebRequest::IsModifiable", uwr_is_modifiable},
        {"UnityEngine.Networking.UnityWebRequest::IsModifiable_Injected", uwr_is_modifiable},
        {"UnityEngine.Networking.UnityWebRequest::get_isModifiable", uwr_is_modifiable},
        {"UnityEngine.Networking.UnityWebRequest::get_isModifiable_Injected", uwr_is_modifiable},
        {"UnityEngine.Networking.UnityWebRequest::IsExecuting", rt_false},
        {"UnityEngine.Networking.UnityWebRequest::IsExecuting_Injected", rt_false},
        {"UnityEngine.Networking.UnityWebRequest::GetResult", uwr_get_result},
        {"UnityEngine.Networking.UnityWebRequest::GetResult_Injected", uwr_get_result},
        {"UnityEngine.Networking.UnityWebRequest::get_result", uwr_get_result},
        {"UnityEngine.Networking.UnityWebRequest::get_result_Injected", uwr_get_result},
        {"UnityEngine.Networking.UnityWebRequest::GetResponseCode", uwr_get_code},
        {"UnityEngine.Networking.UnityWebRequest::GetResponseCode_Injected", uwr_get_code},
        {"UnityEngine.Networking.UnityWebRequest::get_responseCode", uwr_get_code},
        {"UnityEngine.Networking.UnityWebRequest::get_responseCode_Injected", uwr_get_code},
        {"UnityEngine.Networking.UnityWebRequest::GetError", uwr_get_error},
        {"UnityEngine.Networking.UnityWebRequest::GetError_Injected", uwr_get_error},
        {"UnityEngine.Networking.UnityWebRequest::get_error", uwr_get_error},
        {"UnityEngine.Networking.UnityWebRequest::get_error_Injected", uwr_get_error},
        {"UnityEngine.Networking.UnityWebRequest::GetDownloadProgress", one_f32},
        {"UnityEngine.Networking.UnityWebRequest::GetDownloadProgress_Injected", one_f32},
        {"UnityEngine.Networking.UnityWebRequest::GetDownloadedBytes", uwr_get_bytes},
        {"UnityEngine.Networking.UnityWebRequest::GetDownloadedBytes_Injected", uwr_get_bytes},
        {"UnityEngine.Networking.UnityWebRequest::GetWebErrorString", uwr_empty_str},
        {"UnityEngine.Networking.UnityWebRequest::GetWebErrorString_Injected", uwr_empty_str},
        {"UnityEngine.Networking.UnityWebRequest::GetHTTPStatusString", uwr_empty_str},
        {"UnityEngine.Networking.UnityWebRequest::GetHTTPStatusString_Injected", uwr_empty_str},
        {"UnityEngine.Networking.UnityWebRequest::GetResponseHeader", uwr_empty_str},
        {"UnityEngine.Networking.UnityWebRequest::GetResponseHeader_Injected", uwr_empty_str},
        {"UnityEngine.Networking.UnityWebRequest::GetResponseHeaderKeys", ab_get_all_names},
        {"UnityEngine.Networking.UnityWebRequest::GetResponseHeaderKeys_Injected", ab_get_all_names},
        {"UnityEngine.AssetBundle::LoadFromFile_Internal", ab_load_from_file},
        {"UnityEngine.AssetBundle::LoadFromFile_Internal_Injected", ab_load_from_file_inj},
        {"UnityEngine.AssetBundle::LoadFromFileAsync_Internal_Injected",
         ab_load_from_file_async_inj},
        {"UnityEngine.AssetBundle::LoadFromMemory_Internal", null_obj},
        {"UnityEngine.AssetBundle::LoadAsset_Internal", ab_load_asset},
        {"UnityEngine.AssetBundle::LoadAsset_Internal_Injected", ab_load_asset_inj},
        {"UnityEngine.AssetBundle::LoadAssetAsync_Internal", ab_load_asset_async},
        {"UnityEngine.AssetBundle::LoadAssetAsync_Internal_Injected", ab_load_asset_async_inj},
        {"UnityEngine.AssetBundle::LoadAssetWithSubAssets_Internal", ab_load_sub_assets},
        {"UnityEngine.AssetBundle::LoadAssetWithSubAssets_Internal_Injected", ab_load_sub_assets},
        {"UnityEngine.AssetBundle::LoadAssetWithSubAssetsAsync_Internal", ab_load_sub_assets_async},
        {"UnityEngine.AssetBundle::LoadAssetWithSubAssetsAsync_Internal_Injected",
         ab_load_sub_assets_async_inj},
        {"UnityEngine.AssetBundle::LoadAllAssets_Internal", ab_load_all_assets},
        {"UnityEngine.AssetBundle::LoadAllAssets_Internal_Injected", ab_load_all_assets},
        {"UnityEngine.AssetBundle::LoadAllAssetsAsync_Internal", ab_load_all_assets_async},
        {"UnityEngine.AssetBundle::LoadAllAssetsAsync_Internal_Injected",
         ab_load_all_assets_async_inj},
        {"UnityEngine.AssetBundle::GetAllAssetNames", ab_get_all_names},
        {"UnityEngine.AssetBundle::GetAllAssetNames_Injected", ab_get_all_names},
        {"UnityEngine.AssetBundle::get_isStreamedSceneAssetBundle", rt_false},
        {"UnityEngine.AssetBundle::get_isStreamedSceneAssetBundle_Injected", rt_false},
        {"UnityEngine.AssetBundle::Unload", ab_unload},
        {"UnityEngine.AssetBundle::Unload_Injected", ab_unload},
        {"UnityEngine.AssetBundle::UnloadAsync_Injected", ab_unload_async_inj},
        {"UnityEngine.AssetBundleCreateRequest::get_assetBundle", ab_req_get_result},
        {"UnityEngine.AssetBundleCreateRequest::get_assetBundle_Injected", ab_req_get_result_inj},
        {"UnityEngine.AssetBundleRequest::GetResult", ab_req_get_result},
        {"UnityEngine.AssetBundleRequest::GetResult_Injected", ab_req_get_result_inj},
        {"UnityEngine.AssetBundleRequest::get_asset", ab_req_get_result},
        {"UnityEngine.AssetBundleRequest::get_asset_Injected", ab_req_get_result_inj},
        {"UnityEngine.AssetBundleRequest::get_allAssets", ab_req_get_all},
        {"UnityEngine.AssetBundleRequest::get_allAssets_Injected", ab_req_get_all},
        {"UnityEngine.AssetBundleManifest::GetAllAssetBundles", abm_get_all_bundles},
        {"UnityEngine.AssetBundleManifest::GetAllAssetBundles_Injected", abm_get_all_bundles},
        {"UnityEngine.AssetBundleManifest::GetAllAssetBundlesWithVariant", abm_get_variants},
        {"UnityEngine.AssetBundleManifest::GetAllAssetBundlesWithVariant_Injected", abm_get_variants},
        {"UnityEngine.AssetBundleManifest::GetDirectDependencies", abm_get_direct_deps},
        {"UnityEngine.AssetBundleManifest::GetDirectDependencies_Injected", abm_get_direct_deps},
        {"UnityEngine.AssetBundleManifest::GetAllDependencies", abm_get_all_deps},
        {"UnityEngine.AssetBundleManifest::GetAllDependencies_Injected", abm_get_all_deps},
        {"UnityEngine.AssetBundleManifest::GetAssetBundleHash_Injected", abm_get_hash},
    };
    for (const auto& b : bindings) {
        out.add(b.sig, b.fn);
    }
}

} // namespace proscenia
