#include "leanclr_backend.h"

#include "alloc/general_allocation.h"
#include "host/services.h"
#include "public/leanclr.h"
#include "public/leanclr.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct RegisteredIcall {
    unitas_icall_fn fn = nullptr;
    void* user_data = nullptr;
};

struct LeanClrImpl {
    bool initialized = false;
    uint64_t next_handle_id = 1;
    std::vector<std::string> search_dirs;
    std::unordered_map<std::string, std::vector<uint8_t>> memory_assemblies;
    std::unordered_map<std::string, RegisteredIcall> icalls;
    std::unordered_map<unitas_vm_assembly_t, LeanclrAssembly*> assemblies;
    std::unordered_map<unitas_vm_class_t, LeanclrClass*> classes;
    std::unordered_map<unitas_vm_method_t, const LeanclrMethodInfo*> methods;
    std::unordered_map<unitas_vm_object_t, void*> active_handles;
    unitas_script_stats_t stats{};
};

// LeanCLR's file loader callback is global and carries no user_data pointer.
std::mutex g_loader_mutex;
LeanClrImpl* g_active_impl = nullptr;

void set_err(unitas_error_buf_t* out_err, const char* msg) noexcept {
    if (!out_err || !out_err->data || out_err->capacity == 0) {
        return;
    }
    std::snprintf(out_err->data, out_err->capacity, "%s", msg ? msg : "leanclr backend error");
}

LeanClrImpl* get_impl(unitas_script_host_t* host) noexcept {
    return host ? static_cast<LeanClrImpl*>(host->impl) : nullptr;
}

std::string strip_dll_ext(const std::string& name) {
    if (name.size() > 4u) {
        const std::string tail = name.substr(name.size() - 4u);
        if (tail == ".dll" || tail == ".DLL" || tail == ".exe" || tail == ".EXE") {
            return name.substr(0u, name.size() - 4u);
        }
    }
    return name;
}

bool read_into_leanclr_buf(const std::string& path, leanclr::host::FileData& out_data) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return false;
    }
    const auto sz = ifs.tellg();
    if (sz <= 0) {
        return false;
    }
    auto* buf = static_cast<uint8_t*>(
        leanclr::alloc::GeneralAllocation::malloc(static_cast<size_t>(sz)));
    if (!buf) {
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(buf), sz)) {
        leanclr::alloc::GeneralAllocation::free(buf);
        return false;
    }
    out_data.data = buf;
    out_data.length = static_cast<size_t>(sz);
    out_data.shared = false;
    return true;
}

bool leanclr_file_loader(const char* assembly_name, const char* extension,
                         leanclr::host::FileData& file_data) {
    if (!assembly_name || !extension) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_loader_mutex);
    if (!g_active_impl) {
        return false;
    }

    const std::string key = assembly_name;
    if (auto it = g_active_impl->memory_assemblies.find(key);
        it != g_active_impl->memory_assemblies.end() && !it->second.empty()) {
        auto* buf = static_cast<uint8_t*>(
            leanclr::alloc::GeneralAllocation::malloc(it->second.size()));
        if (!buf) return false;
        std::memcpy(buf, it->second.data(), it->second.size());
        file_data.data = buf;
        file_data.length = it->second.size();
        file_data.shared = false;
        return true;
    }

    const std::string filename = std::string(assembly_name) + "." + extension;
    for (const auto& dir : g_active_impl->search_dirs) {
        const std::string direct = dir + "/" + filename;
        if (read_into_leanclr_buf(direct, file_data)) {
            return true;
        }
        const std::string facade = dir + "/Facades/" + filename;
        if (read_into_leanclr_buf(facade, file_data)) {
            return true;
        }
    }
    return false;
}

void lc_destroy(unitas_script_host_t* host) {
    if (!host) return;
    auto* impl = get_impl(host);
    {
        std::lock_guard<std::mutex> lock(g_loader_mutex);
        if (g_active_impl == impl) {
            g_active_impl = nullptr;
        }
    }
    delete impl;
    delete host;
}

unitas_script_status_t lc_init(unitas_script_host_t* host,
                               const unitas_script_host_config_t* config,
                               unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !config) {
        set_err(out_err, "invalid arguments to leanclr init");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    if (config->abi_version != UNITAS_SCRIPT_ABI_VERSION ||
        config->struct_size < sizeof(unitas_script_host_config_t)) {
        set_err(out_err, "ABI mismatch in leanclr init");
        return UNITAS_SCRIPT_ERR_ABI_MISMATCH;
    }

    impl->search_dirs.clear();
    // Prioritize target/game managed dir if provided, then runtime BCL dir.
    if (config->managed_dir_utf8 && config->managed_dir_utf8[0] != '\0') {
        impl->search_dirs.emplace_back(config->managed_dir_utf8);
    }
    if (config->bcl_dir_utf8 && config->bcl_dir_utf8[0] != '\0') {
        impl->search_dirs.emplace_back(config->bcl_dir_utf8);
    }

    {
        std::lock_guard<std::mutex> lock(g_loader_mutex);
        g_active_impl = impl;
    }

    (void)leanclr::host::Services::set_file_loader(leanclr_file_loader);
    const int32_t rc = leanclr_initialize_runtime();
    if (rc != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "leanclr_initialize_runtime failed with code %d", rc);
        set_err(out_err, msg);
        return UNITAS_SCRIPT_ERR_INTERNAL;
    }
    impl->initialized = true;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_shutdown(unitas_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    for (auto& [id, gc_h] : impl->active_handles) {
        if (gc_h) {
            leanclr_release_handle(gc_h);
        }
    }
    impl->active_handles.clear();
    impl->methods.clear();
    impl->classes.clear();
    impl->assemblies.clear();
    impl->icalls.clear();
    impl->memory_assemblies.clear();
    if (impl->initialized) {
        leanclr_shutdown_runtime();
        impl->initialized = false;
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_register_icall(unitas_script_host_t* host, const char* signature_utf8,
                                         unitas_icall_fn fn, void* user_data) {
    auto* impl = get_impl(host);
    if (!impl || !signature_utf8 || !fn) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    impl->icalls[signature_utf8] = RegisteredIcall{fn, user_data};
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_invoke_icall(unitas_script_host_t* host, const char* signature_utf8,
                                       uint32_t argc, const unitas_value_t* argv,
                                       unitas_value_t* out_result, unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !signature_utf8) {
        set_err(out_err, "invalid arguments to leanclr invoke_icall");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->icalls.find(signature_utf8);
    if (it == impl->icalls.end()) {
        set_err(out_err, "icall not registered");
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    ++impl->stats.icall_invokes;
    return it->second.fn(it->second.user_data, host, argc, argv, out_result, out_err);
}

unitas_script_status_t lc_load_assembly_bytes(unitas_script_host_t* host,
                                              const char* assembly_name_utf8,
                                              const uint8_t* bytes, size_t size,
                                              unitas_vm_assembly_t* out_assembly,
                                              unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !assembly_name_utf8 || !out_assembly) {
        set_err(out_err, "invalid arguments to leanclr load_assembly_bytes");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const std::string asm_name = strip_dll_ext(assembly_name_utf8);
    if (bytes && size > 0) {
        std::lock_guard<std::mutex> lock(g_loader_mutex);
        impl->memory_assemblies[asm_name] = std::vector<uint8_t>(bytes, bytes + size);
    }

    LeanclrException* ex = nullptr;
    LeanclrAssembly* ass = leanclr_load_assembly(asm_name.c_str(), &ex);
    if (ex || !ass) {
        char msg[256];
        std::snprintf(msg, sizeof(msg), "leanclr_load_assembly failed for %s (ex=%p)",
                      asm_name.c_str(), static_cast<void*>(ex));
        set_err(out_err, msg);
        return UNITAS_SCRIPT_ERR_IO;
    }
    const unitas_vm_assembly_t handle = impl->next_handle_id++;
    impl->assemblies.emplace(handle, ass);
    impl->stats.loaded_assemblies = impl->assemblies.size();
    *out_assembly = handle;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_load_assembly_file(unitas_script_host_t* host, const char* path_utf8,
                                             unitas_vm_assembly_t* out_assembly,
                                             unitas_error_buf_t* out_err) {
    if (!path_utf8 || !out_assembly) {
        set_err(out_err, "invalid arguments to leanclr load_assembly_file");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    const fs::path p(path_utf8);
    std::string asm_name = strip_dll_ext(p.filename().string());
    if (fs::is_regular_file(p)) {
        std::ifstream ifs(p, std::ios::binary | std::ios::ate);
        if (ifs.is_open()) {
            const auto sz = ifs.tellg();
            if (sz > 0) {
                std::vector<uint8_t> buf(static_cast<size_t>(sz));
                ifs.seekg(0, std::ios::beg);
                if (ifs.read(reinterpret_cast<char*>(buf.data()), sz)) {
                    return lc_load_assembly_bytes(host, asm_name.c_str(), buf.data(), buf.size(),
                                                  out_assembly, out_err);
                }
            }
        }
    }
    return lc_load_assembly_bytes(host, asm_name.c_str(), nullptr, 0, out_assembly, out_err);
}

unitas_script_status_t lc_find_class(unitas_script_host_t* host, unitas_vm_assembly_t assembly,
                                     const char* namespace_utf8, const char* class_name_utf8,
                                     unitas_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !class_name_utf8 || !out_class) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->assemblies.find(assembly);
    if (it == impl->assemblies.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    LeanclrModuleDef* mod = leanclr_get_module_by_assembly(it->second);
    if (!mod) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    std::string full_name =
        (namespace_utf8 && namespace_utf8[0] != '\0')
            ? (std::string(namespace_utf8) + "." + class_name_utf8)
            : std::string(class_name_utf8);
    LeanclrException* ex = nullptr;
    LeanclrClass* klass = leanclr_get_class_by_name(mod, full_name.c_str(), false, &ex);
    if (ex || !klass) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    const unitas_vm_class_t h = impl->next_handle_id++;
    impl->classes.emplace(h, klass);
    *out_class = h;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_find_method(unitas_script_host_t* host, unitas_vm_class_t klass_h,
                                      const char* method_name_utf8, uint32_t /*param_count*/,
                                      unitas_vm_method_t* out_method) {
    auto* impl = get_impl(host);
    if (!impl || !method_name_utf8 || !out_method) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->classes.find(klass_h);
    if (it == impl->classes.end()) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    LeanclrException* ex = nullptr;
    const LeanclrMethodInfo* m =
        leanclr_get_class_method_by_name(it->second, method_name_utf8, &ex);
    if (ex || !m) {
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    const unitas_vm_method_t h = impl->next_handle_id++;
    impl->methods.emplace(h, m);
    *out_method = h;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_create_object(unitas_script_host_t*, unitas_vm_class_t,
                                        unitas_vm_object_t*, unitas_error_buf_t* out_err) {
    set_err(out_err, "create_object via LeanCLR C ABI not yet wired");
    return UNITAS_SCRIPT_ERR_UNSUPPORTED;
}

unitas_script_status_t lc_retain_handle(unitas_script_host_t* host, unitas_vm_object_t obj,
                                        int32_t /*is_weak*/, unitas_vm_gc_handle_t* out_handle) {
    auto* impl = get_impl(host);
    if (!impl || !out_handle || obj == UNITAS_VM_HANDLE_NULL) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    void* gc_h = leanclr_retain_object(reinterpret_cast<void*>(static_cast<uintptr_t>(obj)));
    if (!gc_h) {
        return UNITAS_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    const unitas_vm_gc_handle_t h = impl->next_handle_id++;
    impl->active_handles.emplace(h, gc_h);
    *out_handle = h;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_release_handle(unitas_script_host_t* host,
                                         unitas_vm_gc_handle_t handle) {
    auto* impl = get_impl(host);
    if (!impl) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->active_handles.find(handle);
    if (it != impl->active_handles.end()) {
        leanclr_release_handle(it->second);
        impl->active_handles.erase(it);
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_resolve_handle(unitas_script_host_t* host, unitas_vm_gc_handle_t handle,
                                         unitas_vm_object_t* out_obj) {
    auto* impl = get_impl(host);
    if (!impl || !out_obj) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->active_handles.find(handle);
    if (it == impl->active_handles.end()) {
        *out_obj = UNITAS_VM_HANDLE_NULL;
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    void* target = leanclr_handle_target(it->second);
    *out_obj = static_cast<unitas_vm_object_t>(reinterpret_cast<uintptr_t>(target));
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_invoke_method(unitas_script_host_t* host, unitas_vm_method_t method_h,
                                        unitas_vm_object_t instance_or_null, uint32_t argc,
                                        const unitas_value_t* argv, unitas_value_t* out_result,
                                        unitas_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl) {
        set_err(out_err, "invalid host in leanclr invoke_method");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto it = impl->methods.find(method_h);
    if (it == impl->methods.end()) {
        set_err(out_err, "method handle not found");
        return UNITAS_SCRIPT_ERR_NOT_FOUND;
    }
    const LeanclrMethodInfo* m = it->second;
    const size_t arg_slots = leanclr_get_total_arg_stack_object_size(m);
    const size_t ret_slots = leanclr_get_return_value_stack_object_size(m);
    std::vector<uint64_t> arg_buf(arg_slots > 0 ? arg_slots : 1u, 0u);
    std::vector<uint64_t> ret_buf(ret_slots > 0 ? ret_slots : 1u, 0u);

    auto* stack_args = reinterpret_cast<LeanclrStackObject*>(arg_buf.data());
    auto* stack_ret = reinterpret_cast<LeanclrStackObject*>(ret_buf.data());
    size_t off = 0;
    if (instance_or_null != UNITAS_VM_HANDLE_NULL) {
        void* ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(instance_or_null));
        leanclr_push_argument(stack_args, &off, &ptr, sizeof(ptr));
    }
    for (uint32_t i = 0; i < argc; ++i) {
        const auto& v = argv[i];
        switch (v.kind) {
            case UNITAS_VAL_BOOL: leanclr_push_argument(stack_args, &off, &v.as.b, sizeof(int32_t)); break;
            case UNITAS_VAL_I32: leanclr_push_argument(stack_args, &off, &v.as.i32, sizeof(int32_t)); break;
            case UNITAS_VAL_I64: leanclr_push_argument(stack_args, &off, &v.as.i64, sizeof(int64_t)); break;
            case UNITAS_VAL_U32: leanclr_push_argument(stack_args, &off, &v.as.u32, sizeof(uint32_t)); break;
            case UNITAS_VAL_U64: leanclr_push_argument(stack_args, &off, &v.as.u64, sizeof(uint64_t)); break;
            case UNITAS_VAL_F32: leanclr_push_argument(stack_args, &off, &v.as.f32, sizeof(float)); break;
            case UNITAS_VAL_F64: leanclr_push_argument(stack_args, &off, &v.as.f64, sizeof(double)); break;
            case UNITAS_VAL_PTR: leanclr_push_argument(stack_args, &off, &v.as.ptr, sizeof(void*)); break;
            case UNITAS_VAL_OBJECT: {
                void* p = reinterpret_cast<void*>(static_cast<uintptr_t>(v.as.obj));
                leanclr_push_argument(stack_args, &off, &p, sizeof(void*));
                break;
            }
            default:
                set_err(out_err, "unsupported argument value kind for LeanCLR invoke");
                return UNITAS_SCRIPT_ERR_UNSUPPORTED;
        }
    }

    LeanclrException* ex = nullptr;
    leanclr_invoke_with_buffer(m, stack_args, stack_ret, &ex);
    ++impl->stats.method_invokes;
    if (ex) {
        set_err(out_err, "managed exception raised inside LeanCLR");
        return UNITAS_SCRIPT_ERR_EXCEPTION;
    }
    if (out_result) {
        out_result->kind = UNITAS_VAL_VOID;
        if (ret_slots > 0) {
            out_result->kind = UNITAS_VAL_U64;
            leanclr_get_return_value(stack_ret, &out_result->as.u64, sizeof(uint64_t));
        }
    }
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_collect_garbage(unitas_script_host_t* host, int32_t full_collection) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    if (leanclr_gc_begin(0u)) {
        const uint32_t budget = full_collection ? 0u : 1024u;
        int32_t status = 1;
        for (int i = 0; i < (full_collection ? 10000 : 1) && (status == 1 || status == 2); ++i) {
            status = leanclr_gc_step(0u, budget);
        }
    }
    ++impl->stats.gc_collections;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_get_stats(unitas_script_host_t* host, unitas_script_stats_t* out_stats) {
    auto* impl = get_impl(host);
    if (!impl || !out_stats) {
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    *out_stats = impl->stats;
    return UNITAS_SCRIPT_OK;
}

unitas_script_status_t lc_attach_thread(unitas_script_host_t*) {
    return leanclr_attach_thread() ? UNITAS_SCRIPT_OK : UNITAS_SCRIPT_ERR_INTERNAL;
}

unitas_script_status_t lc_detach_thread(unitas_script_host_t*) {
    return leanclr_detach_thread() ? UNITAS_SCRIPT_OK : UNITAS_SCRIPT_ERR_INTERNAL;
}

const uint32_t kLeanClrCaps = UNITAS_SCRIPT_CAP_CIL_ASSEMBLIES | UNITAS_SCRIPT_CAP_NO_JIT |
                              UNITAS_SCRIPT_CAP_MULTITHREAD | UNITAS_SCRIPT_CAP_REFLECTION |
                              UNITAS_SCRIPT_CAP_PINVOKE | UNITAS_SCRIPT_CAP_GC_HANDLES;

const unitas_script_host_vtable_t kLeanClrVtable = {
    static_cast<uint32_t>(sizeof(unitas_script_host_vtable_t)),
    UNITAS_SCRIPT_ABI_VERSION,
    "leanclr-mono-full",
    kLeanClrCaps,
    lc_destroy,
    lc_init,
    lc_shutdown,
    lc_register_icall,
    lc_invoke_icall,
    lc_load_assembly_bytes,
    lc_load_assembly_file,
    lc_find_class,
    lc_find_method,
    lc_create_object,
    lc_retain_handle,
    lc_release_handle,
    lc_resolve_handle,
    lc_invoke_method,
    lc_collect_garbage,
    lc_get_stats,
    lc_attach_thread,
    lc_detach_thread,
};

unitas_script_status_t lc_create_host(unitas_script_host_t** out_host,
                                      unitas_error_buf_t* out_err) {
    if (!out_host) {
        set_err(out_err, "out_host is null");
        return UNITAS_SCRIPT_ERR_INVALID_ARG;
    }
    auto* impl = new (std::nothrow) LeanClrImpl();
    auto* host = new (std::nothrow) unitas_script_host_t{&kLeanClrVtable, impl};
    if (!impl || !host) {
        delete impl;
        delete host;
        set_err(out_err, "out of memory creating LeanCLR host");
        return UNITAS_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_host = host;
    return UNITAS_SCRIPT_OK;
}

const unitas_script_backend_descriptor_t kLeanClrDescriptor = {
    static_cast<uint32_t>(sizeof(unitas_script_backend_descriptor_t)),
    UNITAS_SCRIPT_ABI_VERSION,
    "leanclr-mono-full",
    kLeanClrCaps,
    lc_create_host,
};

} // namespace

extern "C" {

const unitas_script_backend_descriptor_t* unitas_leanclr_backend_descriptor(void) {
    return &kLeanClrDescriptor;
}

} // extern "C"
