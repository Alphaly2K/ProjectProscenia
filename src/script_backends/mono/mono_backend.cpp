#include "mono_backend.h"
#include "mono_c_abi.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace fs = std::filesystem;

namespace {

static std::mutex g_config_mutex;
static std::string g_mono_lib_override;
static std::atomic<int> g_is_unity_fork{0};
static void (*g_active_log_fn)(int32_t, const char*, void*) = nullptr;
static void* g_active_log_user = nullptr;
static std::mutex g_log_mutex;
static proscenia_mono_api_t g_active_mono_api{};
static std::atomic<bool> g_active_api_ready{false};

bool mono_platform_allows_jit() {
#if defined(__EMSCRIPTEN__) || defined(_WIN32)
    return false;
#elif defined(__APPLE__) && TARGET_OS_IPHONE
    return false;
#else
    return true;
#endif
}

void set_err(proscenia_error_buf_t* out_err, const char* msg) {
    if (!out_err || !out_err->data || out_err->capacity == 0) return;
    std::snprintf(out_err->data, out_err->capacity, "%s", msg ? msg : "unknown mono error");
}

void mono_log_vprintf(const char* fmt, va_list args) {
    if (!fmt) return;
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_active_log_fn) {
        g_active_log_fn(1, buf, g_active_log_user);
    }
}

template <typename T>
class HandleTable {
  public:
    uint64_t intern(T* ptr) {
        if (!ptr) return PROSCENIA_VM_HANDLE_NULL;
        std::lock_guard<std::mutex> lock(mu_);
        if (auto it = to_id_.find(ptr); it != to_id_.end()) {
            return it->second;
        }
        const uint64_t id = next_id_++;
        to_id_.emplace(ptr, id);
        to_ptr_.emplace(id, ptr);
        return id;
    }
    T* get(uint64_t id) const {
        if (id == PROSCENIA_VM_HANDLE_NULL) return nullptr;
        std::lock_guard<std::mutex> lock(mu_);
        auto it = to_ptr_.find(id);
        return it == to_ptr_.end() ? nullptr : it->second;
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mu_);
        to_id_.clear();
        to_ptr_.clear();
        next_id_ = 1u;
    }

  private:
    mutable std::mutex mu_;
    std::unordered_map<T*, uint64_t> to_id_;
    std::unordered_map<uint64_t, T*> to_ptr_;
    uint64_t next_id_ = 1u;
};

struct RegisteredIcall {
    proscenia_script_host_t* host = nullptr;
    proscenia_icall_fn fn = nullptr;
    void* user_data = nullptr;
};

struct FieldEntry {
    MonoClassField* field = nullptr;
    std::string name;
};

struct MonoHostImpl {
    void* dylib = nullptr;
    proscenia_mono_api_t api{};
    MonoDomain* domain = nullptr;
    bool initialized = false;
    bool unity_fork = false;

    HandleTable<MonoAssembly> assemblies;
    HandleTable<MonoClass> classes;
    HandleTable<MonoMethod> methods;
    HandleTable<MonoObject> objects;

    std::mutex icall_mu;
    std::unordered_map<std::string, RegisteredIcall> icalls;

    std::mutex gc_mu;
    std::unordered_map<uint64_t, MonoGCHandle> gc_handles;
    uint64_t next_gc_id = 1u;

    std::mutex field_mu;
    std::unordered_map<uint32_t, FieldEntry> field_by_id;
    std::unordered_map<MonoClassField*, uint32_t> id_by_field;
    uint32_t next_field_id = 1u;

    std::atomic<uint64_t> method_invokes{0};
    std::atomic<uint64_t> icall_invokes{0};
    std::atomic<uint64_t> gc_collections{0};
    std::atomic<uint64_t> loaded_assemblies{0};

    uint32_t intern_field(MonoClassField* f, const char* name) {
        if (!f) return 0u;
        std::lock_guard<std::mutex> lock(field_mu);
        if (auto it = id_by_field.find(f); it != id_by_field.end()) {
            return it->second;
        }
        const uint32_t id = next_field_id++;
        id_by_field.emplace(f, id);
        field_by_id.emplace(id, FieldEntry{f, name ? name : ""});
        return id;
    }

    MonoClassField* lookup_field(uint32_t id) {
        std::lock_guard<std::mutex> lock(field_mu);
        auto it = field_by_id.find(id);
        return it == field_by_id.end() ? nullptr : it->second.field;
    }
};

MonoHostImpl* as_impl(proscenia_script_host_t* host) {
    return host ? static_cast<MonoHostImpl*>(host->impl) : nullptr;
}

#if !defined(_WIN32)
bool load_mono_symbols(void* lib, proscenia_mono_api_t& api) {
    auto req = [&](auto& dst, const char* name) -> bool {
        using Fn = std::remove_reference_t<decltype(dst)>;
        dst = reinterpret_cast<Fn>(::dlsym(lib, name));
        return dst != nullptr;
    };
    auto opt = [&](auto& dst, const char* name) {
        using Fn = std::remove_reference_t<decltype(dst)>;
        dst = reinterpret_cast<Fn>(::dlsym(lib, name));
    };

    const bool core_ok =
        req(api.set_assemblies_path, "mono_set_assemblies_path") &&
        req(api.jit_init_version, "mono_jit_init_version") &&
        req(api.jit_cleanup, "mono_jit_cleanup") &&
        req(api.domain_get, "mono_domain_get") &&
        req(api.image_open_from_data_with_name, "mono_image_open_from_data_with_name") &&
        req(api.assembly_load_from_full, "mono_assembly_load_from_full") &&
        req(api.domain_assembly_open, "mono_domain_assembly_open") &&
        req(api.assembly_get_image, "mono_assembly_get_image") &&
        req(api.class_from_name, "mono_class_from_name") &&
        req(api.class_from_mono_type, "mono_class_from_mono_type") &&
        req(api.class_get_parent, "mono_class_get_parent") &&
        req(api.class_get_name, "mono_class_get_name") &&
        req(api.class_is_valuetype, "mono_class_is_valuetype") &&
        req(api.class_is_subclass_of, "mono_class_is_subclass_of") &&
        req(api.get_object_class, "mono_get_object_class") &&
        req(api.get_byte_class, "mono_get_byte_class") &&
        req(api.get_single_class, "mono_get_single_class") &&
        req(api.get_string_class, "mono_get_string_class") &&
        req(api.class_get_method_from_name, "mono_class_get_method_from_name") &&
        req(api.method_signature, "mono_method_signature") &&
        req(api.signature_get_return_type, "mono_signature_get_return_type") &&
        req(api.class_get_field_from_name, "mono_class_get_field_from_name") &&
        req(api.class_get_fields, "mono_class_get_fields") &&
        req(api.field_get_name, "mono_field_get_name") &&
        req(api.field_get_type, "mono_field_get_type") &&
        req(api.field_get_flags, "mono_field_get_flags") &&
        req(api.field_get_value, "mono_field_get_value") &&
        req(api.field_set_value, "mono_field_set_value") &&
        req(api.field_set_value_object, "mono_field_set_value_object") &&
        req(api.type_get_type, "mono_type_get_type") &&
        req(api.type_size, "mono_type_size") &&
        req(api.reflection_type_get_type, "mono_reflection_type_get_type") &&
        req(api.object_new, "mono_object_new") &&
        req(api.object_get_class, "mono_object_get_class") &&
        req(api.runtime_object_init, "mono_runtime_object_init") &&
        req(api.runtime_invoke, "mono_runtime_invoke") &&
        req(api.object_unbox, "mono_object_unbox") &&
        req(api.value_box, "mono_value_box") &&
        req(api.add_internal_call, "mono_add_internal_call") &&
        req(api.string_new, "mono_string_new") &&
        req(api.string_to_utf8, "mono_string_to_utf8") &&
        req(api.g_free, "mono_free") &&
        req(api.array_new, "mono_array_new") &&
        req(api.array_length, "mono_array_length") &&
        req(api.array_addr_with_size, "mono_array_addr_with_size") &&
        req(api.array_element_size, "mono_array_element_size") &&
        req(api.gchandle_new, "mono_gchandle_new") &&
        req(api.gchandle_new_weakref, "mono_gchandle_new_weakref") &&
        req(api.gchandle_get_target, "mono_gchandle_get_target") &&
        req(api.gchandle_free, "mono_gchandle_free") &&
        req(api.gc_collect, "mono_gc_collect") &&
        req(api.gc_get_used_size, "mono_gc_get_used_size") &&
        req(api.gc_get_heap_size, "mono_gc_get_heap_size") &&
        req(api.thread_attach, "mono_thread_attach") &&
        req(api.thread_detach, "mono_thread_detach");

    if (!core_ok) {
        return false;
    }

    // Optional Unity-Technologies/mono fork extension hooks.
    opt(api.unity_set_embeddinghostname, "mono_unity_set_embeddinghostname");
    opt(api.unity_domain_set_config, "mono_unity_domain_set_config");
    opt(api.unity_jit_cleanup, "mono_unity_jit_cleanup");
    opt(api.unity_set_vprintf_func, "mono_unity_set_vprintf_func");
    opt(api.set_signal_chaining, "mono_set_signal_chaining");
    opt(api.set_crash_chaining, "mono_set_crash_chaining");
    return true;
}

std::vector<std::string> candidate_mono_paths() {
    std::vector<std::string> out;
    {
        std::lock_guard<std::mutex> lock(g_config_mutex);
        if (!g_mono_lib_override.empty()) {
            out.push_back(g_mono_lib_override);
            return out;
        }
    }
    if (const char* env_u = std::getenv("PROSCENIA_UNITY_MONO_LIB"); env_u && env_u[0]) {
        out.emplace_back(env_u);
    }
    if (const char* env_m = std::getenv("PROSCENIA_MONO_LIB"); env_m && env_m[0]) {
        out.emplace_back(env_m);
    }
#if defined(__APPLE__)
    out.emplace_back("libmonobdwgc-2.0.dylib");
    out.emplace_back("/opt/homebrew/lib/libmonobdwgc-2.0.dylib");
    out.emplace_back("/usr/local/lib/libmonobdwgc-2.0.dylib");
    out.emplace_back("/opt/homebrew/lib/libmonosgen-2.0.dylib");
    out.emplace_back("/usr/local/lib/libmonosgen-2.0.dylib");
    out.emplace_back(
        "/Library/Frameworks/Mono.framework/Versions/Current/lib/libmonosgen-2.0.dylib");
#else
    out.emplace_back("libmonobdwgc-2.0.so");
    out.emplace_back("libmonobdwgc-2.0.so.1");
    out.emplace_back("libmonosgen-2.0.so");
    out.emplace_back("libmonosgen-2.0.so.1");
#endif
    return out;
}
#endif

proscenia_field_kind_t classify_mono_type(const proscenia_mono_api_t& api, MonoType* type,
                                          uint32_t& out_scalar_size,
                                          proscenia_field_kind_t& out_elem) {
    out_scalar_size = 0;
    out_elem = PROSCENIA_FIELD_UNSUPPORTED;
    if (!type) return PROSCENIA_FIELD_UNSUPPORTED;
    const int32_t kind = api.type_get_type(type);
    switch (kind) {
    case PROSCENIA_MONO_TYPE_BOOLEAN:
        out_scalar_size = 1;
        return PROSCENIA_FIELD_BOOL;
    case PROSCENIA_MONO_TYPE_I1:
        out_scalar_size = 1;
        return PROSCENIA_FIELD_I8;
    case PROSCENIA_MONO_TYPE_U1:
        out_scalar_size = 1;
        return PROSCENIA_FIELD_U8;
    case PROSCENIA_MONO_TYPE_I2:
        out_scalar_size = 2;
        return PROSCENIA_FIELD_I16;
    case PROSCENIA_MONO_TYPE_U2:
        out_scalar_size = 2;
        return PROSCENIA_FIELD_U16;
    case PROSCENIA_MONO_TYPE_CHAR:
        out_scalar_size = 2;
        return PROSCENIA_FIELD_CHAR;
    case PROSCENIA_MONO_TYPE_I4:
        out_scalar_size = 4;
        return PROSCENIA_FIELD_I32;
    case PROSCENIA_MONO_TYPE_U4:
        out_scalar_size = 4;
        return PROSCENIA_FIELD_U32;
    case PROSCENIA_MONO_TYPE_I8:
    case PROSCENIA_MONO_TYPE_I:
        out_scalar_size = 8;
        return PROSCENIA_FIELD_I64;
    case PROSCENIA_MONO_TYPE_U8:
    case PROSCENIA_MONO_TYPE_U:
    case PROSCENIA_MONO_TYPE_PTR:
        out_scalar_size = 8;
        return PROSCENIA_FIELD_U64;
    case PROSCENIA_MONO_TYPE_R4:
        out_scalar_size = 4;
        return PROSCENIA_FIELD_F32;
    case PROSCENIA_MONO_TYPE_R8:
        out_scalar_size = 8;
        return PROSCENIA_FIELD_F64;
    case PROSCENIA_MONO_TYPE_STRING:
        return PROSCENIA_FIELD_STRING;
    case PROSCENIA_MONO_TYPE_VALUETYPE:
        return PROSCENIA_FIELD_SERIALIZABLE_VALUE;
    case PROSCENIA_MONO_TYPE_CLASS:
    case PROSCENIA_MONO_TYPE_OBJECT:
    case PROSCENIA_MONO_TYPE_GENERICINST:
        return PROSCENIA_FIELD_SERIALIZABLE_CLASS;
    case PROSCENIA_MONO_TYPE_SZARRAY:
        return PROSCENIA_FIELD_ARRAY;
    default:
        return PROSCENIA_FIELD_UNSUPPORTED;
    }
}

void mono_destroy(proscenia_script_host_t* host) {
    if (!host) return;
    auto* impl = as_impl(host);
    if (impl) {
        if (impl->initialized && impl->domain) {
            if (impl->api.unity_jit_cleanup) {
                impl->api.unity_jit_cleanup(impl->domain);
            } else if (impl->api.jit_cleanup) {
                impl->api.jit_cleanup(impl->domain);
            }
            impl->domain = nullptr;
            impl->initialized = false;
        }
#if !defined(_WIN32)
        if (impl->dylib) {
            ::dlclose(impl->dylib);
            impl->dylib = nullptr;
        }
#endif
        g_active_api_ready.store(false, std::memory_order_release);
        g_is_unity_fork.store(0, std::memory_order_release);
        delete impl;
    }
    delete host;
}

proscenia_script_status_t mono_init(proscenia_script_host_t* host,
                                    const proscenia_script_host_config_t* config,
                                    proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !config) {
        set_err(out_err, "invalid arguments to mono init");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (config->abi_version != PROSCENIA_SCRIPT_ABI_VERSION ||
        config->struct_size < sizeof(proscenia_script_host_config_t)) {
        set_err(out_err, "ABI mismatch in mono init");
        return PROSCENIA_SCRIPT_ERR_ABI_MISMATCH;
    }
    if (config->forbid_jit != 0u || !mono_platform_allows_jit()) {
        set_err(out_err, "MonoJIT backend requires JIT (forbid_jit=0 on a JIT-capable target)");
        return PROSCENIA_SCRIPT_ERR_JIT_FORBIDDEN;
    }
#if defined(_WIN32)
    set_err(out_err, "MonoJIT dlopen backend is not enabled on _WIN32");
    return PROSCENIA_SCRIPT_ERR_UNSUPPORTED;
#else
    if (impl->initialized) {
        return PROSCENIA_SCRIPT_OK;
    }
    void* lib = nullptr;
    std::string last_err;
    for (const auto& path : candidate_mono_paths()) {
        void* cand = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!cand) {
            last_err = ::dlerror() ? ::dlerror() : "dlopen failed";
            continue;
        }
        proscenia_mono_api_t api{};
        if (!load_mono_symbols(cand, api)) {
            last_err = "missing required Mono embedding symbols in " + path;
            ::dlclose(cand);
            continue;
        }
        lib = cand;
        impl->api = api;
        break;
    }
    if (!lib) {
        std::string msg = "failed to load Unity-Mono/Mono runtime library";
        if (!last_err.empty()) {
            msg += ": " + last_err;
        }
        set_err(out_err, msg.c_str());
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }

    impl->dylib = lib;
    impl->unity_fork = (impl->api.unity_domain_set_config != nullptr ||
                        impl->api.unity_jit_cleanup != nullptr ||
                        impl->api.unity_set_embeddinghostname != nullptr);
    g_is_unity_fork.store(impl->unity_fork ? 1 : 0, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(g_log_mutex);
        g_active_log_fn = config->log_fn;
        g_active_log_user = config->log_user_data;
    }
    if (impl->api.set_signal_chaining) {
        impl->api.set_signal_chaining(1);
    }
    if (impl->api.set_crash_chaining) {
        impl->api.set_crash_chaining(1);
    }
    if (impl->api.unity_set_embeddinghostname) {
        impl->api.unity_set_embeddinghostname("Proscenia");
    }
    if (impl->api.unity_set_vprintf_func && config->log_fn) {
        impl->api.unity_set_vprintf_func(mono_log_vprintf);
    }

    std::string asm_path;
    if (config->bcl_dir_utf8 && config->bcl_dir_utf8[0] != '\0') {
        asm_path += config->bcl_dir_utf8;
    }
    if (config->managed_dir_utf8 && config->managed_dir_utf8[0] != '\0') {
        if (!asm_path.empty()) asm_path.push_back(':');
        asm_path += config->managed_dir_utf8;
    }
    if (!asm_path.empty()) {
        impl->api.set_assemblies_path(asm_path.c_str());
    }

    impl->domain = impl->api.jit_init_version("Proscenia", "v4.0.30319");
    if (!impl->domain) {
        ::dlclose(impl->dylib);
        impl->dylib = nullptr;
        set_err(out_err, "mono_jit_init_version returned NULL");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    if (impl->api.unity_domain_set_config) {
        const char* base_dir =
            (config->managed_dir_utf8 && config->managed_dir_utf8[0]) ? config->managed_dir_utf8
                                                                      : ".";
        impl->api.unity_domain_set_config(impl->domain, base_dir, "");
    }

    g_active_mono_api = impl->api;
    g_active_api_ready.store(true, std::memory_order_release);
    impl->initialized = true;
    return PROSCENIA_SCRIPT_OK;
#endif
}

proscenia_script_status_t mono_shutdown(proscenia_script_host_t* host) {
    auto* impl = as_impl(host);
    if (!impl) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (impl->initialized && impl->domain) {
        {
            std::lock_guard<std::mutex> lock(impl->gc_mu);
            for (const auto& kv : impl->gc_handles) {
                impl->api.gchandle_free(kv.second);
            }
            impl->gc_handles.clear();
        }
        if (impl->api.unity_jit_cleanup) {
            impl->api.unity_jit_cleanup(impl->domain);
        } else {
            impl->api.jit_cleanup(impl->domain);
        }
        impl->domain = nullptr;
        impl->initialized = false;
    }
    impl->assemblies.clear();
    impl->classes.clear();
    impl->methods.clear();
    impl->objects.clear();
    {
        std::lock_guard<std::mutex> lock(impl->field_mu);
        impl->field_by_id.clear();
        impl->id_by_field.clear();
    }
    g_active_api_ready.store(false, std::memory_order_release);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_register_icall(proscenia_script_host_t* host,
                                              const char* signature_utf8, proscenia_icall_fn fn,
                                              void* user_data) {
    auto* impl = as_impl(host);
    if (!impl || !signature_utf8 || !fn) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(impl->icall_mu);
    impl->icalls[signature_utf8] = RegisteredIcall{host, fn, user_data};
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_invoke_icall(proscenia_script_host_t* host,
                                            const char* signature_utf8, uint32_t argc,
                                            const proscenia_value_t* argv,
                                            proscenia_value_t* out_result,
                                            proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !signature_utf8) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    RegisteredIcall entry{};
    {
        std::lock_guard<std::mutex> lock(impl->icall_mu);
        auto it = impl->icalls.find(signature_utf8);
        if (it == impl->icalls.end()) {
            set_err(out_err, "icall not registered");
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        }
        entry = it->second;
    }
    impl->icall_invokes.fetch_add(1, std::memory_order_relaxed);
    return entry.fn(entry.user_data, entry.host, argc, argv, out_result, out_err);
}

proscenia_script_status_t mono_load_assembly_bytes(proscenia_script_host_t* host,
                                                   const char* assembly_name_utf8,
                                                   const uint8_t* bytes, size_t size,
                                                   proscenia_vm_assembly_t* out_assembly,
                                                   proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !assembly_name_utf8 || !out_assembly) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (!bytes || size == 0) {
        MonoAssembly* a = impl->api.domain_assembly_open(impl->domain, assembly_name_utf8);
        if (!a) {
            set_err(out_err, "mono_domain_assembly_open failed");
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        }
        *out_assembly = impl->assemblies.intern(a);
        impl->loaded_assemblies.fetch_add(1, std::memory_order_relaxed);
        return PROSCENIA_SCRIPT_OK;
    }
    MonoImageOpenStatus status = PROSCENIA_MONO_IMAGE_OK;
    MonoImage* img = impl->api.image_open_from_data_with_name(
        const_cast<char*>(reinterpret_cast<const char*>(bytes)), static_cast<uint32_t>(size), 1,
        &status, 0, assembly_name_utf8);
    if (!img || status != PROSCENIA_MONO_IMAGE_OK) {
        set_err(out_err, "mono_image_open_from_data_with_name failed");
        return PROSCENIA_SCRIPT_ERR_IO;
    }
    MonoAssembly* a =
        impl->api.assembly_load_from_full(img, assembly_name_utf8, &status, 0);
    if (!a || status != PROSCENIA_MONO_IMAGE_OK) {
        set_err(out_err, "mono_assembly_load_from_full failed");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    *out_assembly = impl->assemblies.intern(a);
    impl->loaded_assemblies.fetch_add(1, std::memory_order_relaxed);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_load_assembly_file(proscenia_script_host_t* host,
                                                  const char* path_utf8,
                                                  proscenia_vm_assembly_t* out_assembly,
                                                  proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !path_utf8 || !out_assembly) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    MonoAssembly* a = impl->api.domain_assembly_open(impl->domain, path_utf8);
    if (!a) {
        set_err(out_err, "mono_domain_assembly_open failed for file");
        return PROSCENIA_SCRIPT_ERR_IO;
    }
    *out_assembly = impl->assemblies.intern(a);
    impl->loaded_assemblies.fetch_add(1, std::memory_order_relaxed);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_find_class(proscenia_script_host_t* host,
                                          proscenia_vm_assembly_t assembly,
                                          const char* namespace_utf8,
                                          const char* class_name_utf8,
                                          proscenia_vm_class_t* out_class) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !class_name_utf8 || !out_class) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    MonoAssembly* a = impl->assemblies.get(assembly);
    if (!a) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoImage* img = impl->api.assembly_get_image(a);
    if (!img) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoClass* k = impl->api.class_from_name(img, namespace_utf8 ? namespace_utf8 : "",
                                             class_name_utf8);
    if (!k) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_class = impl->classes.intern(k);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_find_method(proscenia_script_host_t* host,
                                           proscenia_vm_class_t klass,
                                           const char* method_name_utf8, uint32_t param_count,
                                           proscenia_vm_method_t* out_method) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !method_name_utf8 || !out_method) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    MonoClass* k = impl->classes.get(klass);
    if (!k) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoMethod* m = impl->api.class_get_method_from_name(k, method_name_utf8,
                                                         static_cast<int32_t>(param_count));
    if (!m) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_method = impl->methods.intern(m);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_create_object(proscenia_script_host_t* host,
                                             proscenia_vm_class_t klass,
                                             proscenia_vm_object_t* out_object,
                                             proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_object) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoClass* k = impl->classes.get(klass);
    if (!k) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoObject* obj = impl->api.object_new(impl->domain, k);
    if (!obj) {
        set_err(out_err, "mono_object_new failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    impl->api.runtime_object_init(obj);
    *out_object = impl->objects.intern(obj);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_retain_handle(proscenia_script_host_t* host,
                                             proscenia_vm_object_t obj_h, int32_t is_weak,
                                             proscenia_vm_gc_handle_t* out_handle) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_handle) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoObject* obj = impl->objects.get(obj_h);
    if (!obj) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoGCHandle gh =
        is_weak ? impl->api.gchandle_new_weakref(obj, 0) : impl->api.gchandle_new(obj, 0);
    if (gh == 0) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    std::lock_guard<std::mutex> lock(impl->gc_mu);
    const uint64_t id = impl->next_gc_id++;
    impl->gc_handles.emplace(id, gh);
    *out_handle = id;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_release_handle(proscenia_script_host_t* host,
                                              proscenia_vm_gc_handle_t handle) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(impl->gc_mu);
    auto it = impl->gc_handles.find(handle);
    if (it == impl->gc_handles.end()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    impl->api.gchandle_free(it->second);
    impl->gc_handles.erase(it);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_resolve_handle(proscenia_script_host_t* host,
                                              proscenia_vm_gc_handle_t handle,
                                              proscenia_vm_object_t* out_obj) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_obj) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoGCHandle gh = 0;
    {
        std::lock_guard<std::mutex> lock(impl->gc_mu);
        auto it = impl->gc_handles.find(handle);
        if (it == impl->gc_handles.end()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        gh = it->second;
    }
    MonoObject* target = impl->api.gchandle_get_target(gh);
    *out_obj = target ? impl->objects.intern(target) : PROSCENIA_VM_HANDLE_NULL;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_invoke_method(proscenia_script_host_t* host,
                                             proscenia_vm_method_t method_h,
                                             proscenia_vm_object_t instance_or_null,
                                             uint32_t argc, const proscenia_value_t* argv,
                                             proscenia_value_t* out_result,
                                             proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoMethod* method = impl->methods.get(method_h);
    if (!method) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoObject* inst =
        instance_or_null ? impl->objects.get(instance_or_null) : nullptr;

    std::vector<proscenia_value_t> storage(argc);
    std::vector<void*> params(argc, nullptr);
    for (uint32_t i = 0; i < argc; ++i) {
        storage[i] = argv[i];
        switch (argv[i].kind) {
        case PROSCENIA_VAL_BOOL:
            params[i] = &storage[i].as.b;
            break;
        case PROSCENIA_VAL_I32:
            params[i] = &storage[i].as.i32;
            break;
        case PROSCENIA_VAL_U32:
            params[i] = &storage[i].as.u32;
            break;
        case PROSCENIA_VAL_I64:
            params[i] = &storage[i].as.i64;
            break;
        case PROSCENIA_VAL_U64:
            params[i] = &storage[i].as.u64;
            break;
        case PROSCENIA_VAL_F32:
            params[i] = &storage[i].as.f32;
            break;
        case PROSCENIA_VAL_F64:
            params[i] = &storage[i].as.f64;
            break;
        case PROSCENIA_VAL_PTR:
            params[i] = &storage[i].as.ptr;
            break;
        case PROSCENIA_VAL_OBJECT:
            params[i] = impl->objects.get(argv[i].as.obj);
            break;
        case PROSCENIA_VAL_UTF8_VIEW: {
            std::string s(argv[i].as.utf8.data ? argv[i].as.utf8.data : "",
                          argv[i].as.utf8.length);
            params[i] = impl->api.string_new(impl->domain, s.c_str());
            break;
        }
        default:
            params[i] = &storage[i].as.v4;
            break;
        }
    }

    MonoObject* exc = nullptr;
    MonoObject* ret = impl->api.runtime_invoke(method, inst, argc ? params.data() : nullptr, &exc);
    impl->method_invokes.fetch_add(1, std::memory_order_relaxed);
    if (exc) {
        set_err(out_err, "managed exception thrown inside Mono runtime_invoke");
        return PROSCENIA_SCRIPT_ERR_EXCEPTION;
    }
    if (out_result) {
        std::memset(out_result, 0, sizeof(*out_result));
        out_result->kind = PROSCENIA_VAL_VOID;
        if (ret) {
            MonoMethodSignature* sig = impl->api.method_signature(method);
            MonoType* rt = sig ? impl->api.signature_get_return_type(sig) : nullptr;
            const int32_t tk = rt ? impl->api.type_get_type(rt) : PROSCENIA_MONO_TYPE_OBJECT;
            void* unboxed = impl->api.object_unbox(ret);
            switch (tk) {
            case PROSCENIA_MONO_TYPE_VOID:
                out_result->kind = PROSCENIA_VAL_VOID;
                break;
            case PROSCENIA_MONO_TYPE_BOOLEAN:
                out_result->kind = PROSCENIA_VAL_BOOL;
                out_result->as.b = unboxed ? (*static_cast<uint8_t*>(unboxed) != 0) : 0;
                break;
            case PROSCENIA_MONO_TYPE_I4:
                out_result->kind = PROSCENIA_VAL_I32;
                out_result->as.i32 = unboxed ? *static_cast<int32_t*>(unboxed) : 0;
                break;
            case PROSCENIA_MONO_TYPE_U4:
                out_result->kind = PROSCENIA_VAL_U32;
                out_result->as.u32 = unboxed ? *static_cast<uint32_t*>(unboxed) : 0u;
                break;
            case PROSCENIA_MONO_TYPE_I8:
                out_result->kind = PROSCENIA_VAL_I64;
                out_result->as.i64 = unboxed ? *static_cast<int64_t*>(unboxed) : 0;
                break;
            case PROSCENIA_MONO_TYPE_U8:
                out_result->kind = PROSCENIA_VAL_U64;
                out_result->as.u64 = unboxed ? *static_cast<uint64_t*>(unboxed) : 0u;
                break;
            case PROSCENIA_MONO_TYPE_R4:
                out_result->kind = PROSCENIA_VAL_F32;
                out_result->as.f32 = unboxed ? *static_cast<float*>(unboxed) : 0.0f;
                break;
            case PROSCENIA_MONO_TYPE_R8:
                out_result->kind = PROSCENIA_VAL_F64;
                out_result->as.f64 = unboxed ? *static_cast<double*>(unboxed) : 0.0;
                break;
            default:
                out_result->kind = PROSCENIA_VAL_OBJECT;
                out_result->as.obj = impl->objects.intern(ret);
                break;
            }
        }
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_collect_garbage(proscenia_script_host_t* host,
                                               int32_t full_collection) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    impl->api.gc_collect(full_collection ? 2 : 0);
    impl->gc_collections.fetch_add(1, std::memory_order_relaxed);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_get_stats(proscenia_script_host_t* host,
                                         proscenia_script_stats_t* out_stats) {
    auto* impl = as_impl(host);
    if (!impl || !out_stats) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    out_stats->method_invokes = impl->method_invokes.load(std::memory_order_relaxed);
    out_stats->icall_invokes = impl->icall_invokes.load(std::memory_order_relaxed);
    out_stats->gc_collections = impl->gc_collections.load(std::memory_order_relaxed);
    out_stats->managed_heap_bytes =
        impl->initialized ? static_cast<uint64_t>(std::max<int64_t>(0, impl->api.gc_get_used_size()))
                          : 0u;
    out_stats->loaded_assemblies = impl->loaded_assemblies.load(std::memory_order_relaxed);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_attach_thread(proscenia_script_host_t* host) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    return impl->api.thread_attach(impl->domain) ? PROSCENIA_SCRIPT_OK
                                                 : PROSCENIA_SCRIPT_ERR_INTERNAL;
}

proscenia_script_status_t mono_detach_thread(proscenia_script_host_t* host) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    // Note: callers must only detach threads attached via attach_current_thread.
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_set_field_ptr(proscenia_script_host_t* host,
                                             proscenia_vm_object_t obj_h,
                                             const char* field_name_utf8, void* ptr_value) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !field_name_utf8) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoObject* obj = impl->objects.get(obj_h);
    if (!obj) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoClass* k = impl->api.object_get_class(obj);
    MonoClassField* f = k ? impl->api.class_get_field_from_name(k, field_name_utf8) : nullptr;
    if (!f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    impl->api.field_set_value(obj, f, &ptr_value);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_get_field_ptr(proscenia_script_host_t* host,
                                             proscenia_vm_object_t obj_h,
                                             const char* field_name_utf8, void** out_ptr_value) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !field_name_utf8 || !out_ptr_value) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    MonoObject* obj = impl->objects.get(obj_h);
    if (!obj) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoClass* k = impl->api.object_get_class(obj);
    MonoClassField* f = k ? impl->api.class_get_field_from_name(k, field_name_utf8) : nullptr;
    if (!f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    void* val = nullptr;
    impl->api.field_get_value(obj, f, &val);
    *out_ptr_value = val;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_create_byte_array(proscenia_script_host_t* host,
                                                 const uint8_t* data, size_t length,
                                                 proscenia_vm_object_t* out_array,
                                                 proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_array) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoArray* arr = impl->api.array_new(impl->domain, impl->api.get_byte_class(), length);
    if (!arr) {
        set_err(out_err, "mono_array_new(byte) failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    if (data && length > 0) {
        char* dst = impl->api.array_addr_with_size(arr, 1, 0);
        if (dst) std::memcpy(dst, data, length);
    }
    *out_array = impl->objects.intern(reinterpret_cast<MonoObject*>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_create_object_from_type(proscenia_script_host_t* host,
                                                       proscenia_vm_object_t system_type_obj,
                                                       proscenia_vm_object_t* out_object,
                                                       proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_object) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoObject* t_obj = impl->objects.get(system_type_obj);
    if (!t_obj) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoType* mt =
        impl->api.reflection_type_get_type(reinterpret_cast<MonoReflectionType*>(t_obj));
    MonoClass* k = mt ? impl->api.class_from_mono_type(mt) : nullptr;
    if (!k) {
        set_err(out_err, "failed to resolve MonoClass from System.Type");
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    MonoObject* obj = impl->api.object_new(impl->domain, k);
    if (!obj) {
        set_err(out_err, "mono_object_new failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    impl->api.runtime_object_init(obj);
    *out_object = impl->objects.intern(obj);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_set_field_object(proscenia_script_host_t* host,
                                                proscenia_vm_object_t obj_h,
                                                const char* field_name_utf8,
                                                proscenia_vm_object_t value_obj) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !field_name_utf8) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoObject* obj = impl->objects.get(obj_h);
    if (!obj) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoClass* k = impl->api.object_get_class(obj);
    MonoClassField* f = k ? impl->api.class_get_field_from_name(k, field_name_utf8) : nullptr;
    if (!f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoObject* val = value_obj ? impl->objects.get(value_obj) : nullptr;
    impl->api.field_set_value_object(impl->domain, obj, f, val);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_create_string_array(proscenia_script_host_t* host,
                                                   const proscenia_utf8_view_t* items, size_t count,
                                                   proscenia_vm_object_t* out_array,
                                                   proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_array) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoArray* arr = impl->api.array_new(impl->domain, impl->api.get_string_class(), count);
    if (!arr) {
        set_err(out_err, "mono_array_new(string) failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    for (size_t i = 0; i < count; ++i) {
        std::string s(items[i].data ? items[i].data : "", items[i].length);
        MonoString* ms = impl->api.string_new(impl->domain, s.c_str());
        char* slot = impl->api.array_addr_with_size(arr, static_cast<int32_t>(sizeof(void*)), i);
        if (slot) std::memcpy(slot, &ms, sizeof(ms));
    }
    *out_array = impl->objects.intern(reinterpret_cast<MonoObject*>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_get_gc_handle_intptr(proscenia_script_host_t* host,
                                                    proscenia_vm_gc_handle_t handle,
                                                    void** out_intptr) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_intptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(impl->gc_mu);
    auto it = impl->gc_handles.find(handle);
    if (it == impl->gc_handles.end()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_intptr = reinterpret_cast<void*>(static_cast<uintptr_t>(it->second));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_is_instance_of_type(proscenia_script_host_t* host,
                                                   proscenia_vm_object_t obj_h,
                                                   proscenia_vm_object_t system_type_obj,
                                                   int32_t* out_is_instance) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_is_instance) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    *out_is_instance = 0;
    MonoObject* obj = impl->objects.get(obj_h);
    MonoObject* t_obj = impl->objects.get(system_type_obj);
    if (!obj || !t_obj) return PROSCENIA_SCRIPT_OK;
    MonoType* mt =
        impl->api.reflection_type_get_type(reinterpret_cast<MonoReflectionType*>(t_obj));
    MonoClass* target_k = mt ? impl->api.class_from_mono_type(mt) : nullptr;
    MonoClass* obj_k = impl->api.object_get_class(obj);
    if (obj_k && target_k) {
        *out_is_instance = impl->api.class_is_subclass_of(obj_k, target_k, 1) ? 1 : 0;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_get_object_class(proscenia_script_host_t* host,
                                                proscenia_vm_object_t obj_h,
                                                proscenia_vm_class_t* out_class) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_class) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoObject* obj = impl->objects.get(obj_h);
    if (!obj) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoClass* k = impl->api.object_get_class(obj);
    if (!k) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_class = impl->classes.intern(k);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_get_serializable_fields(proscenia_script_host_t* host,
                                                       proscenia_vm_class_t klass_h,
                                                       proscenia_field_desc_t* out_fields,
                                                       size_t max_fields, size_t* out_count) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_count) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoClass* root = impl->classes.get(klass_h);
    if (!root) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;

    std::vector<MonoClass*> chain;
    for (MonoClass* c = root; c; c = impl->api.class_get_parent(c)) {
        chain.push_back(c);
    }
    std::reverse(chain.begin(), chain.end());

    size_t count = 0;
    for (MonoClass* c : chain) {
        void* iter = nullptr;
        while (MonoClassField* f = impl->api.class_get_fields(c, &iter)) {
            const uint32_t flags = impl->api.field_get_flags(f);
            if ((flags & PROSCENIA_MONO_FIELD_ATTR_STATIC) != 0u ||
                (flags & PROSCENIA_MONO_FIELD_ATTR_LITERAL) != 0u) {
                continue;
            }
            const char* name = impl->api.field_get_name(f);
            MonoType* ftype = impl->api.field_get_type(f);
            uint32_t scalar_size = 0;
            proscenia_field_kind_t elem = PROSCENIA_FIELD_UNSUPPORTED;
            const proscenia_field_kind_t fk =
                classify_mono_type(impl->api, ftype, scalar_size, elem);
            if (fk == PROSCENIA_FIELD_UNSUPPORTED) continue;
            if (out_fields && count < max_fields) {
                proscenia_field_desc_t d{};
                d.name = name;
                d.field_id = impl->intern_field(f, name);
                d.kind = fk;
                d.elem_kind = elem;
                d.scalar_size = scalar_size;
                if (fk == PROSCENIA_FIELD_SERIALIZABLE_VALUE ||
                    fk == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
                    MonoClass* vk = impl->api.class_from_mono_type(ftype);
                    d.value_class = vk ? impl->classes.intern(vk) : PROSCENIA_VM_HANDLE_NULL;
                }
                out_fields[count] = d;
            }
            ++count;
        }
    }
    *out_count = count;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_set_field_data(proscenia_script_host_t* host,
                                              proscenia_vm_object_t obj_h, uint32_t field_id,
                                              proscenia_field_kind_t kind, const void* data_ptr,
                                              size_t data_size) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !data_ptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoObject* obj = impl->objects.get(obj_h);
    MonoClassField* f = impl->lookup_field(field_id);
    if (!obj || !f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;

    if (kind == PROSCENIA_FIELD_STRING) {
        std::string s(static_cast<const char*>(data_ptr), data_size);
        MonoString* ms = impl->api.string_new(impl->domain, s.c_str());
        impl->api.field_set_value_object(impl->domain, obj, f, reinterpret_cast<MonoObject*>(ms));
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_UNITY_OBJECT || kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS ||
        kind == PROSCENIA_FIELD_ARRAY || kind == PROSCENIA_FIELD_LIST) {
        proscenia_vm_object_t vh = PROSCENIA_VM_HANDLE_NULL;
        if (data_size >= sizeof(vh)) std::memcpy(&vh, data_ptr, sizeof(vh));
        MonoObject* vo = vh ? impl->objects.get(vh) : nullptr;
        impl->api.field_set_value_object(impl->domain, obj, f, vo);
        return PROSCENIA_SCRIPT_OK;
    }
    impl->api.field_set_value(obj, f, const_cast<void*>(data_ptr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_get_field_data(proscenia_script_host_t* host,
                                              proscenia_vm_object_t obj_h, uint32_t field_id,
                                              proscenia_field_kind_t kind, void* out_buf,
                                              size_t buf_size, size_t* out_size) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_buf || !out_size) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    MonoObject* obj = impl->objects.get(obj_h);
    MonoClassField* f = impl->lookup_field(field_id);
    if (!obj || !f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;

    if (kind == PROSCENIA_FIELD_STRING || kind == PROSCENIA_FIELD_UNITY_OBJECT ||
        kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS || kind == PROSCENIA_FIELD_ARRAY ||
        kind == PROSCENIA_FIELD_LIST) {
        if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
        MonoObject* vo = nullptr;
        impl->api.field_get_value(obj, f, &vo);
        proscenia_vm_object_t vh = vo ? impl->objects.intern(vo) : PROSCENIA_VM_HANDLE_NULL;
        std::memcpy(out_buf, &vh, sizeof(vh));
        *out_size = sizeof(vh);
        return PROSCENIA_SCRIPT_OK;
    }
    MonoType* ft = impl->api.field_get_type(f);
    int32_t align = 0;
    const int32_t sz = ft ? impl->api.type_size(ft, &align) : 0;
    if (sz <= 0 || static_cast<size_t>(sz) > buf_size) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    impl->api.field_get_value(obj, f, out_buf);
    *out_size = static_cast<size_t>(sz);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_create_object_array(proscenia_script_host_t* host,
                                                   proscenia_vm_class_t elem_class,
                                                   const proscenia_vm_object_t* items, size_t count,
                                                   proscenia_vm_object_t* out_array,
                                                   proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_array) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoClass* ek = elem_class ? impl->classes.get(elem_class) : impl->api.get_object_class();
    if (!ek) ek = impl->api.get_object_class();
    MonoArray* arr = impl->api.array_new(impl->domain, ek, count);
    if (!arr) {
        set_err(out_err, "mono_array_new(object) failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    for (size_t i = 0; i < count; ++i) {
        MonoObject* item = (items && items[i]) ? impl->objects.get(items[i]) : nullptr;
        char* slot = impl->api.array_addr_with_size(arr, static_cast<int32_t>(sizeof(void*)), i);
        if (slot) std::memcpy(slot, &item, sizeof(item));
    }
    *out_array = impl->objects.intern(reinterpret_cast<MonoObject*>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_create_object_array_from_type(proscenia_script_host_t* host,
                                                             proscenia_vm_object_t system_type_obj,
                                                             const proscenia_vm_object_t* items,
                                                             size_t count,
                                                             proscenia_vm_object_t* out_array,
                                                             proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_array) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoObject* t_obj = impl->objects.get(system_type_obj);
    MonoType* mt =
        t_obj ? impl->api.reflection_type_get_type(reinterpret_cast<MonoReflectionType*>(t_obj))
              : nullptr;
    MonoClass* ek = mt ? impl->api.class_from_mono_type(mt) : impl->api.get_object_class();
    return mono_create_object_array(host, ek ? impl->classes.intern(ek) : 0u, items, count,
                                    out_array, out_err);
}

proscenia_script_status_t mono_get_field_bytes(proscenia_script_host_t* host,
                                               proscenia_vm_object_t obj_h,
                                               const char* field_name_utf8, void* out_buf,
                                               size_t buf_size, size_t* out_size) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !field_name_utf8 || !out_buf || !out_size) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    MonoObject* obj = impl->objects.get(obj_h);
    if (!obj) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoClass* k = impl->api.object_get_class(obj);
    MonoClassField* f = k ? impl->api.class_get_field_from_name(k, field_name_utf8) : nullptr;
    if (!f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoType* ft = impl->api.field_get_type(f);
    int32_t align = 0;
    const int32_t sz = ft ? impl->api.type_size(ft, &align) : 0;
    if (sz <= 0 || static_cast<size_t>(sz) > buf_size) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    impl->api.field_get_value(obj, f, out_buf);
    *out_size = static_cast<size_t>(sz);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_get_array_data(proscenia_script_host_t* host,
                                              proscenia_vm_object_t array_obj,
                                              const void** out_data, size_t* out_length,
                                              size_t* out_elem_size) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_data || !out_length || !out_elem_size) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* arr = reinterpret_cast<MonoArray*>(impl->objects.get(array_obj));
    if (!arr) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoClass* k = impl->api.object_get_class(reinterpret_cast<MonoObject*>(arr));
    const int32_t esz = k ? impl->api.array_element_size(k) : 0;
    if (esz <= 0) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    *out_length = static_cast<size_t>(impl->api.array_length(arr));
    *out_elem_size = static_cast<size_t>(esz);
    *out_data = impl->api.array_addr_with_size(arr, esz, 0);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_create_string(proscenia_script_host_t* host,
                                             proscenia_utf8_view_t utf8,
                                             proscenia_vm_object_t* out_string,
                                             proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_string) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    std::string s(utf8.data ? utf8.data : "", utf8.length);
    MonoString* ms = impl->api.string_new(impl->domain, s.c_str());
    if (!ms) {
        set_err(out_err, "mono_string_new failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_string = impl->objects.intern(reinterpret_cast<MonoObject*>(ms));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_create_float_array(proscenia_script_host_t* host, size_t length,
                                                  proscenia_vm_object_t* out_array,
                                                  proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_array) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    MonoArray* arr = impl->api.array_new(impl->domain, impl->api.get_single_class(), length);
    if (!arr) {
        set_err(out_err, "mono_array_new(float) failed");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_array = impl->objects.intern(reinterpret_cast<MonoObject*>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_write_array_data(proscenia_script_host_t* host,
                                                proscenia_vm_object_t array_obj,
                                                size_t element_offset, const void* src_data,
                                                size_t byte_length) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || (!src_data && byte_length > 0)) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* arr = reinterpret_cast<MonoArray*>(impl->objects.get(array_obj));
    if (!arr) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoClass* k = impl->api.object_get_class(reinterpret_cast<MonoObject*>(arr));
    const int32_t esz = k ? impl->api.array_element_size(k) : 0;
    const size_t len = static_cast<size_t>(impl->api.array_length(arr));
    if (esz <= 0 || element_offset > len ||
        byte_length > (len - element_offset) * static_cast<size_t>(esz)) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (byte_length > 0) {
        char* dst = impl->api.array_addr_with_size(arr, esz, element_offset);
        if (!dst) return PROSCENIA_SCRIPT_ERR_INTERNAL;
        std::memcpy(dst, src_data, byte_length);
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_read_string_utf8(proscenia_script_host_t* host,
                                                proscenia_vm_object_t string_obj, char* out_buf,
                                                size_t buf_size, size_t* out_len) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_len) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    auto* ms = reinterpret_cast<MonoString*>(impl->objects.get(string_obj));
    if (!ms) {
        *out_len = 0;
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    char* utf8 = impl->api.string_to_utf8(ms);
    if (!utf8) {
        *out_len = 0;
        return PROSCENIA_SCRIPT_OK;
    }
    const size_t len = std::strlen(utf8);
    *out_len = len;
    if (out_buf && buf_size > 0) {
        const size_t copy = std::min(len, buf_size);
        std::memcpy(out_buf, utf8, copy);
    }
    impl->api.g_free(utf8);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_box_value_bytes(proscenia_script_host_t* host,
                                               proscenia_vm_class_t value_class,
                                               const void* data_ptr, size_t data_size,
                                               proscenia_vm_object_t* out_object) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !data_ptr || !out_object || data_size == 0) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    MonoClass* vk = impl->classes.get(value_class);
    if (!vk) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    MonoObject* boxed = impl->api.value_box(impl->domain, vk, const_cast<void*>(data_ptr));
    if (!boxed) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    *out_object = impl->objects.intern(boxed);
    return PROSCENIA_SCRIPT_OK;
}

const proscenia_script_host_vtable_t kMonoVtable = {
    sizeof(proscenia_script_host_vtable_t),
    PROSCENIA_SCRIPT_ABI_VERSION,
    "mono-jit",
    PROSCENIA_SCRIPT_CAP_CIL_ASSEMBLIES | PROSCENIA_SCRIPT_CAP_MULTITHREAD |
        PROSCENIA_SCRIPT_CAP_REFLECTION | PROSCENIA_SCRIPT_CAP_PINVOKE |
        PROSCENIA_SCRIPT_CAP_GC_HANDLES,
    mono_destroy,
    mono_init,
    mono_shutdown,
    mono_register_icall,
    mono_invoke_icall,
    mono_load_assembly_bytes,
    mono_load_assembly_file,
    mono_find_class,
    mono_find_method,
    mono_create_object,
    mono_retain_handle,
    mono_release_handle,
    mono_resolve_handle,
    mono_invoke_method,
    mono_collect_garbage,
    mono_get_stats,
    mono_attach_thread,
    mono_detach_thread,
    mono_set_field_ptr,
    mono_get_field_ptr,
    mono_create_byte_array,
    mono_create_object_from_type,
    mono_set_field_object,
    mono_create_string_array,
    mono_get_gc_handle_intptr,
    mono_is_instance_of_type,
    mono_get_object_class,
    mono_get_serializable_fields,
    mono_set_field_data,
    nullptr, /* set_field_list_or_array */
    mono_create_object_array,
    mono_create_object_array_from_type,
    mono_get_field_bytes,
    mono_get_array_data,
    mono_create_string,
    mono_create_float_array,
    mono_write_array_data,
    mono_get_field_data,
    mono_read_string_utf8,
    mono_box_value_bytes,
};

proscenia_script_status_t mono_create_host(proscenia_script_host_t** out_host,
                                           proscenia_error_buf_t* out_err) {
    if (!out_host) {
        set_err(out_err, "out_host is null");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* impl = new (std::nothrow) MonoHostImpl();
    auto* host = new (std::nothrow) proscenia_script_host_t{&kMonoVtable, impl};
    if (!impl || !host) {
        delete impl;
        delete host;
        set_err(out_err, "out of memory creating mono host");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_host = host;
    return PROSCENIA_SCRIPT_OK;
}

const proscenia_script_backend_descriptor_t kMonoDescriptor = {
    sizeof(proscenia_script_backend_descriptor_t),
    PROSCENIA_SCRIPT_ABI_VERSION,
    "mono-jit",
    PROSCENIA_SCRIPT_CAP_CIL_ASSEMBLIES | PROSCENIA_SCRIPT_CAP_MULTITHREAD |
        PROSCENIA_SCRIPT_CAP_REFLECTION | PROSCENIA_SCRIPT_CAP_PINVOKE |
        PROSCENIA_SCRIPT_CAP_GC_HANDLES,
    mono_create_host,
};

} // namespace

extern "C" const proscenia_script_backend_descriptor_t* proscenia_mono_backend_descriptor(void) {
    return &kMonoDescriptor;
}

extern "C" void proscenia_mono_set_library_path(const char* mono_lib_utf8) {
    std::lock_guard<std::mutex> lock(g_config_mutex);
    g_mono_lib_override = (mono_lib_utf8 && mono_lib_utf8[0]) ? mono_lib_utf8 : "";
}

extern "C" int proscenia_mono_register_native_icall(const char* signature_utf8,
                                                    const void* native_fn_ptr) {
    if (!signature_utf8 || !native_fn_ptr || !g_active_api_ready.load(std::memory_order_acquire)) {
        return -1;
    }
    if (!g_active_mono_api.add_internal_call) {
        return -1;
    }
    g_active_mono_api.add_internal_call(signature_utf8, native_fn_ptr);
    return 0;
}

extern "C" int proscenia_mono_is_unity_fork(void) {
    return g_is_unity_fork.load(std::memory_order_acquire);
}
