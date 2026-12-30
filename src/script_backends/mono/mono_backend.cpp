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
#include <cerrno>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(PROSCENIA_HAS_LIBFFI)
#include <ffi.h>
#endif

namespace fs = std::filesystem;

namespace {

static std::mutex g_config_mutex;
static std::string g_mono_lib_override;
static std::atomic<int> g_is_unity_fork{0};
std::atomic<proscenia_mono_image_decode_fn> g_mono_image_decoder{nullptr};
std::mutex g_mono_opus_mu;
proscenia_mono_opus_ops_t g_mono_opus_ops{};
std::mutex g_mono_steam_mu;
proscenia_steamworks_provider_t g_mono_steam_provider{};
std::string g_mono_steam_dylib_path;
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

struct MonoHostImpl;

#if defined(PROSCENIA_HAS_LIBFFI)
struct IcallClosure {
    ffi_cif cif{};
    std::vector<ffi_type*> arg_types;
    std::vector<int32_t> param_kinds;
    std::vector<bool> param_byref;
    std::vector<uint32_t> param_val_size;
    int32_t ret_kind = PROSCENIA_MONO_TYPE_VOID;
    uint32_t ret_val_size = 0;
    bool is_instance = false;
    ffi_closure* closure = nullptr;
    void* code_ptr = nullptr;
    ~IcallClosure() {
        if (closure) {
            ffi_closure_free(closure);
            closure = nullptr;
        }
    }
};
#endif

struct RegisteredIcall {
    proscenia_script_host_t* host = nullptr;
    MonoHostImpl* impl = nullptr;
    proscenia_icall_fn fn = nullptr;
    void* user_data = nullptr;
    std::string signature;
#if defined(PROSCENIA_HAS_LIBFFI)
    std::unique_ptr<IcallClosure> ffi;
#endif
};

struct FieldEntry {
    MonoClassField* field = nullptr;
    std::string name;
};

struct MonoHostImpl {
    void* dylib = nullptr;
    proscenia_mono_api_t api{};
    MonoDomain* domain = nullptr;
    std::atomic<bool> alive{false};
    bool initialized = false;
    bool unity_fork = false;

    HandleTable<MonoAssembly> assemblies;
    HandleTable<MonoClass> classes;
    HandleTable<MonoMethod> methods;
    HandleTable<MonoObject> objects;

    std::string managed_dir;
    std::string bcl_dir;

    bool unity_meta_resolved = false;
    MonoClass* cls_unity_object = nullptr;
    MonoClass* cls_serialize_field = nullptr;
    MonoClass* cls_serialize_ref = nullptr;

    std::mutex img_mu;
    std::vector<MonoImage*> loaded_images;

    std::recursive_mutex icall_mu;
    std::unordered_map<std::string, std::unique_ptr<RegisteredIcall>> icalls;
#if defined(PROSCENIA_HAS_LIBFFI)
    std::vector<std::unique_ptr<IcallClosure>> extra_closures;
#endif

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
        if (!dst) {
            std::fprintf(stderr, "[mono] missing required symbol: %s\n", name);
            return false;
        }
        return true;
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

    // Optional signature inspection & runtime dir hooks (used by Unity-Mono + libffi bridge).
    opt(api.field_set_value_object, "mono_field_set_value_object");
    opt(api.set_dirs, "mono_set_dirs");
    opt(api.dllmap_insert, "mono_dllmap_insert");
    opt(api.install_assembly_load_hook, "mono_install_assembly_load_hook");
    opt(api.class_get_nested_types, "mono_class_get_nested_types");
    opt(api.class_get_namespace, "mono_class_get_namespace");
    opt(api.class_get_element_class, "mono_class_get_element_class");
    opt(api.class_get_flags, "mono_class_get_flags");
    opt(api.class_is_enum, "mono_class_is_enum");
    opt(api.class_is_delegate, "mono_class_is_delegate");
    opt(api.class_enum_basetype, "mono_class_enum_basetype");
    opt(api.class_array_element_size, "mono_class_array_element_size");
    opt(api.custom_attrs_from_field, "mono_custom_attrs_from_field");
    opt(api.custom_attrs_has_attr, "mono_custom_attrs_has_attr");
    opt(api.custom_attrs_free, "mono_custom_attrs_free");
    opt(api.unity_class_is_interface, "mono_unity_class_is_interface");
    opt(api.unity_class_get_generic_type_definition, "mono_unity_class_get_generic_type_definition");
    opt(api.unity_class_get_generic_argument_count, "mono_unity_class_get_generic_argument_count");
    opt(api.unity_class_get_generic_argument_at, "mono_unity_class_get_generic_argument_at");
    opt(api.get_boolean_class, "mono_get_boolean_class");
    opt(api.get_sbyte_class, "mono_get_sbyte_class");
    opt(api.get_int16_class, "mono_get_int16_class");
    opt(api.get_uint16_class, "mono_get_uint16_class");
    opt(api.get_char_class, "mono_get_char_class");
    opt(api.get_int32_class, "mono_get_int32_class");
    opt(api.get_uint32_class, "mono_get_uint32_class");
    opt(api.get_int64_class, "mono_get_int64_class");
    opt(api.get_uint64_class, "mono_get_uint64_class");
    opt(api.get_double_class, "mono_get_double_class");
    opt(api.class_get_methods, "mono_class_get_methods");
    opt(api.method_get_name, "mono_method_get_name");
    opt(api.method_get_flags, "mono_method_get_flags");
    opt(api.object_to_string, "mono_object_to_string");
    opt(api.signature_is_instance, "mono_signature_is_instance");
    opt(api.signature_get_param_count, "mono_signature_get_param_count");
    opt(api.signature_get_params, "mono_signature_get_params");
    opt(api.type_is_byref, "mono_type_is_byref");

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
#else
    out.emplace_back("libmonobdwgc-2.0.so");
    out.emplace_back("libmonobdwgc-2.0.so.1");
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

#if !defined(_WIN32)
void on_mono_assembly_load(MonoAssembly* assembly, void* user_data);
#endif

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
    if (impl->api.unity_set_embeddinghostname) {
        impl->api.unity_set_embeddinghostname("Proscenia");
    }
    if (impl->api.unity_set_vprintf_func && config->log_fn) {
        impl->api.unity_set_vprintf_func(mono_log_vprintf);
    }

    if (config->managed_dir_utf8 && config->managed_dir_utf8[0] != '\0') {
        impl->managed_dir = config->managed_dir_utf8;
    }
    if (config->bcl_dir_utf8 && config->bcl_dir_utf8[0] != '\0') {
        impl->bcl_dir = config->bcl_dir_utf8;
    }

    // Derive lib/ and etc/ when bcl_dir follows standard Mono layout (.../lib/mono/4.5).
    if (impl->api.set_dirs && !impl->bcl_dir.empty()) {
        fs::path p(impl->bcl_dir);
        std::error_code ec;
        if (p.filename() == "4.5" && p.parent_path().filename() == "mono") {
            fs::path lib_dir = p.parent_path().parent_path();
            fs::path etc_dir = lib_dir.parent_path() / "etc";
            if (fs::is_directory(lib_dir, ec)) {
                impl->api.set_dirs(lib_dir.c_str(),
                                   fs::is_directory(etc_dir, ec) ? etc_dir.c_str()
                                                                   : lib_dir.c_str());
            }
        }
    }

    std::string asm_path;
    if (!impl->bcl_dir.empty()) {
        asm_path += impl->bcl_dir;
    }
    if (!impl->managed_dir.empty()) {
        if (!asm_path.empty()) asm_path.push_back(':');
        asm_path += impl->managed_dir;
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
    if (impl->api.dllmap_insert) {
        auto map_fn = [&](const char* dll, const char* func, const char* target) {
            impl->api.dllmap_insert(nullptr, dll, func, "__Internal", target);
        };
        for (const char* dll : {"kernel32", "kernel32.dll", "KERNEL32.DLL"}) {
            map_fn(dll, "GetUserDefaultUILanguage", "proscenia_mono_win32_ui_lang");
            map_fn(dll, "CloseHandle", "proscenia_mono_win32_one");
            map_fn(dll, "SetThreadErrorMode", "proscenia_mono_win32_one");
            map_fn(dll, "GetFileAttributesExW", "proscenia_mono_get_file_attributes_ex_w");
            map_fn(dll, "GetFileAttributesEx", "proscenia_mono_get_file_attributes_ex_w");
            map_fn(dll, "DeleteFileW", "proscenia_mono_delete_file_w");
            map_fn(dll, "DeleteFile", "proscenia_mono_delete_file_w");
            map_fn(dll, "GetTimeZoneInformation", "proscenia_mono_get_tz_info");
            map_fn(dll, "GetDynamicTimeZoneInformation", "proscenia_mono_get_dynamic_tz_info");
        }
        for (const char* dll : {"user32", "user32.dll", "USER32.DLL"}) {
            for (const char* fn :
                 {"IsIconic", "FindWindow", "FindWindowA", "FindWindowW", "ClientToScreen",
                  "SetCursorPos", "GetCursorPos", "SetWindowText", "SetWindowTextA",
                  "SetWindowTextW", "GetActiveWindow", "GetForegroundWindow", "ShowWindow",
                  "MoveWindow", "GetWindowRect", "GetClientRect"}) {
                map_fn(dll, fn, "proscenia_mono_win32_zero");
            }
        }
        for (const char* dll : {"aokanaproc", "aokanaproc.dll"}) {
            map_fn(dll, "InitAspect", "proscenia_mono_win32_noop_void");
            map_fn(dll, "MovePointerPos", "proscenia_mono_win32_noop_void");
            map_fn(dll, "decodewebp", "proscenia_mono_decodewebp");
            map_fn(dll, "opdec_load", "proscenia_mono_opdec_load");
            map_fn(dll, "opdec_info", "proscenia_mono_opdec_info");
            map_fn(dll, "opdec_read", "proscenia_mono_opdec_read");
            map_fn(dll, "opdec_seek", "proscenia_mono_opdec_seek");
            map_fn(dll, "opdec_free", "proscenia_mono_opdec_free");
        }
        for (const char* dll : {"WebP", "webp", "libwebp"}) {
            map_fn(dll, "decodewebp", "proscenia_mono_decodewebp");
        }
        // Steamworks P/Invoke shims: register per-function overrides FIRST, then DLL-wide
        // fallback LAST because mono_dllmap_insert prepends to global_dll_map and
        // mono_dllmap_lookup_list matches the first DLL entry then refines by exact func name.
        std::string steam_dylib_path;
        {
            std::lock_guard<std::mutex> lock(g_mono_steam_mu);
            steam_dylib_path = g_mono_steam_dylib_path;
        }
        static constexpr const char* kSteamClientGetters[] = {
            "GetISteamUser",          "GetISteamFriends",       "GetISteamMatchmaking",
            "GetISteamMatchmakingServers",
            "GetISteamGenericInterface",
            "GetISteamUserStats",     "GetISteamApps",          "GetISteamNetworking",
            "GetISteamRemoteStorage", "GetISteamScreenshots",   "GetISteamGameSearch",
            "GetISteamHTTP",          "GetISteamController",    "GetISteamUGC",
            "GetISteamAppList",       "GetISteamMusic",         "GetISteamMusicRemote",
            "GetISteamHTMLSurface",   "GetISteamInventory",     "GetISteamVideo",
            "GetISteamParentalSettings",
            "GetISteamInput",         "GetISteamParties",       "GetISteamRemotePlay",
            "GetISteamGameServer",    "GetISteamGameServerStats",
        };
        for (const char* dll : {"i:steam_api", "i:steam_api.dll", "i:steam_api64",
                                "i:steam_api64.dll", "i:CSteamworks", "i:CSteamworks.dll"}) {
            map_fn(dll, "SteamAPI_Init", "proscenia_mono_steam_init");
            map_fn(dll, "SteamAPI_InitSafe", "proscenia_mono_steam_init");
            map_fn(dll, "SteamAPI_InitFlat", "proscenia_mono_steam_init_flat");
            map_fn(dll, "SteamInternal_SteamAPI_Init", "proscenia_mono_steam_internal_init");
            map_fn(dll, "SteamAPI_Shutdown", "proscenia_mono_steam_shutdown");
            map_fn(dll, "SteamAPI_RunCallbacks", "proscenia_mono_steam_run_callbacks");
            map_fn(dll, "SteamAPI_IsSteamRunning", "proscenia_mono_steam_is_running");
            map_fn(dll, "SteamAPI_RestartAppIfNecessary", "proscenia_mono_steam_restart");
            map_fn(dll, "SteamAPI_GetHSteamPipe", "proscenia_mono_steam_get_pipe");
            map_fn(dll, "SteamAPI_GetHSteamUser", "proscenia_mono_steam_get_user");
            map_fn(dll, "SteamInternal_CreateInterface", "proscenia_mono_steam_create_interface");
            map_fn(dll, "SteamAPI_ISteamClient_GetISteamUtils",
                   "proscenia_mono_steam_client_get_utils");
            map_fn(dll, "ISteamClient_GetISteamUtils", "proscenia_mono_steam_client_get_utils");
            map_fn(dll, "SteamAPI_ISteamUserStats_RequestCurrentStats",
                   "proscenia_mono_steam_req_current_stats");
            map_fn(dll, "ISteamUserStats_RequestCurrentStats",
                   "proscenia_mono_steam_req_current_stats");
            map_fn(dll, "SteamAPI_ISteamUtils_SetWarningMessageHook",
                   "proscenia_mono_steam_noop_void");
            map_fn(dll, "ISteamUtils_SetWarningMessageHook", "proscenia_mono_steam_noop_void");
            map_fn(dll, "SteamAPI_ISteamClient_SetWarningMessageHook",
                   "proscenia_mono_steam_noop_void");
            map_fn(dll, "ISteamClient_SetWarningMessageHook", "proscenia_mono_steam_noop_void");
            for (const char* getter : kSteamClientGetters) {
                const std::string target = std::string("proscenia_mono_steam_client_") + getter;
                const std::string flat_fn = std::string("SteamAPI_ISteamClient_") + getter;
                const std::string short_fn = std::string("ISteamClient_") + getter;
                map_fn(dll, flat_fn.c_str(), target.c_str());
                map_fn(dll, short_fn.c_str(), target.c_str());
            }
            if (!steam_dylib_path.empty()) {
                impl->api.dllmap_insert(nullptr, dll, nullptr, steam_dylib_path.c_str(), nullptr);
            }
        }
    }

    g_active_mono_api = impl->api;
    g_active_api_ready.store(true, std::memory_order_release);
    impl->alive.store(true, std::memory_order_release);
    impl->initialized = true;
    if (impl->api.install_assembly_load_hook) {
        impl->api.install_assembly_load_hook(on_mono_assembly_load, impl);
    }
    return PROSCENIA_SCRIPT_OK;
#endif
}

proscenia_script_status_t mono_shutdown(proscenia_script_host_t* host) {
    auto* impl = as_impl(host);
    if (!impl) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    impl->alive.store(false, std::memory_order_release);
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
    {
        std::lock_guard<std::recursive_mutex> lock(impl->icall_mu);
        impl->icalls.clear();
#if defined(PROSCENIA_HAS_LIBFFI)
        impl->extra_closures.clear();
#endif
    }
    {
        std::lock_guard<std::mutex> lock(impl->img_mu);
        impl->loaded_images.clear();
    }
    g_active_api_ready.store(false, std::memory_order_release);
    return PROSCENIA_SCRIPT_OK;
}

#if defined(PROSCENIA_HAS_LIBFFI)
ffi_type* get_vec2_ffi_type() {
    static ffi_type* elems[] = {&ffi_type_float, &ffi_type_float, nullptr};
    static ffi_type t = {0, 0, FFI_TYPE_STRUCT, elems};
    return &t;
}
ffi_type* get_vec3_ffi_type() {
    static ffi_type* elems[] = {&ffi_type_float, &ffi_type_float, &ffi_type_float, nullptr};
    static ffi_type t = {0, 0, FFI_TYPE_STRUCT, elems};
    return &t;
}
ffi_type* get_vec4_ffi_type() {
    static ffi_type* elems[] = {&ffi_type_float, &ffi_type_float, &ffi_type_float, &ffi_type_float,
                                nullptr};
    static ffi_type t = {0, 0, FFI_TYPE_STRUCT, elems};
    return &t;
}

int32_t effective_mono_kind(const proscenia_mono_api_t& api, MonoType* type, uint32_t& out_val_sz) {
    out_val_sz = 0;
    if (!type) return PROSCENIA_MONO_TYPE_VOID;
    const int32_t kind = api.type_get_type(type);
    if (kind == PROSCENIA_MONO_TYPE_VALUETYPE) {
        MonoClass* k = api.class_from_mono_type(type);
        if (k && api.class_is_enum && api.class_enum_basetype && api.class_is_enum(k)) {
            if (MonoType* bt = api.class_enum_basetype(k)) {
                return api.type_get_type(bt);
            }
        }
        int32_t align = 0;
        const int32_t sz = api.type_size(type, &align);
        if (sz > 0) out_val_sz = static_cast<uint32_t>(sz);
    }
    return kind;
}

ffi_type* mono_kind_to_ffi_type(int32_t kind, bool byref, uint32_t val_sz) {
    if (byref) return &ffi_type_pointer;
    switch (kind) {
    case PROSCENIA_MONO_TYPE_VOID:
        return &ffi_type_void;
    case PROSCENIA_MONO_TYPE_BOOLEAN:
    case PROSCENIA_MONO_TYPE_U1:
        return &ffi_type_uint8;
    case PROSCENIA_MONO_TYPE_I1:
        return &ffi_type_sint8;
    case PROSCENIA_MONO_TYPE_U2:
    case PROSCENIA_MONO_TYPE_CHAR:
        return &ffi_type_uint16;
    case PROSCENIA_MONO_TYPE_I2:
        return &ffi_type_sint16;
    case PROSCENIA_MONO_TYPE_I4:
        return &ffi_type_sint32;
    case PROSCENIA_MONO_TYPE_U4:
        return &ffi_type_uint32;
    case PROSCENIA_MONO_TYPE_I8:
    case PROSCENIA_MONO_TYPE_I:
        return &ffi_type_sint64;
    case PROSCENIA_MONO_TYPE_U8:
    case PROSCENIA_MONO_TYPE_U:
        return &ffi_type_uint64;
    case PROSCENIA_MONO_TYPE_R4:
        return &ffi_type_float;
    case PROSCENIA_MONO_TYPE_R8:
        return &ffi_type_double;
    case PROSCENIA_MONO_TYPE_VALUETYPE:
        if (val_sz == 4) return &ffi_type_sint32;
        if (val_sz == 8) return get_vec2_ffi_type();
        if (val_sz == 12) return get_vec3_ffi_type();
        if (val_sz == 16) return get_vec4_ffi_type();
        return nullptr;
    case PROSCENIA_MONO_TYPE_STRING:
    case PROSCENIA_MONO_TYPE_PTR:
    case PROSCENIA_MONO_TYPE_CLASS:
    case PROSCENIA_MONO_TYPE_OBJECT:
    case PROSCENIA_MONO_TYPE_GENERICINST:
    case PROSCENIA_MONO_TYPE_SZARRAY:
        return &ffi_type_pointer;
    default:
        return nullptr;
    }
}

void mono_icall_ffi_trampoline(ffi_cif*, void* ret, void** args, void* user_data) {
    auto* entry = static_cast<RegisteredIcall*>(user_data);
    if (!entry || !entry->impl || !entry->fn || !entry->ffi) return;
    MonoHostImpl* impl = entry->impl;
    const IcallClosure& cl = *entry->ffi;

    const size_t total = cl.param_kinds.size() + (cl.is_instance ? 1u : 0u);
    std::vector<proscenia_value_t> argv(total);
    std::vector<char*> temp_utf8;
    size_t ai = 0;

    if (cl.is_instance) {
        MonoObject* self_obj = *static_cast<MonoObject**>(args[ai]);
        argv[ai].kind = PROSCENIA_VAL_OBJECT;
        argv[ai].as.obj = self_obj ? impl->objects.intern(self_obj) : PROSCENIA_VM_HANDLE_NULL;
        ++ai;
    }

    for (size_t p = 0; p < cl.param_kinds.size(); ++p, ++ai) {
        const int32_t kind = cl.param_kinds[p];
        const bool byref = cl.param_byref[p];
        if (byref) {
            argv[ai].kind = PROSCENIA_VAL_PTR;
            argv[ai].as.ptr = *static_cast<void**>(args[ai]);
            continue;
        }
        switch (kind) {
        case PROSCENIA_MONO_TYPE_BOOLEAN:
            argv[ai].kind = PROSCENIA_VAL_BOOL;
            argv[ai].as.b = (*static_cast<uint8_t*>(args[ai]) != 0) ? 1 : 0;
            break;
        case PROSCENIA_MONO_TYPE_I1:
            argv[ai].kind = PROSCENIA_VAL_I32;
            argv[ai].as.i32 = *static_cast<int8_t*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_U1:
            argv[ai].kind = PROSCENIA_VAL_U32;
            argv[ai].as.u32 = *static_cast<uint8_t*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_I2:
            argv[ai].kind = PROSCENIA_VAL_I32;
            argv[ai].as.i32 = *static_cast<int16_t*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_U2:
        case PROSCENIA_MONO_TYPE_CHAR:
            argv[ai].kind = PROSCENIA_VAL_U32;
            argv[ai].as.u32 = *static_cast<uint16_t*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_I4:
            argv[ai].kind = PROSCENIA_VAL_I32;
            argv[ai].as.i32 = *static_cast<int32_t*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_U4:
            argv[ai].kind = PROSCENIA_VAL_U32;
            argv[ai].as.u32 = *static_cast<uint32_t*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_I8:
            argv[ai].kind = PROSCENIA_VAL_I64;
            argv[ai].as.i64 = *static_cast<int64_t*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_U8:
            argv[ai].kind = PROSCENIA_VAL_U64;
            argv[ai].as.u64 = *static_cast<uint64_t*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_I:
        case PROSCENIA_MONO_TYPE_U:
            argv[ai].kind = PROSCENIA_VAL_PTR;
            argv[ai].as.ptr = *static_cast<void**>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_R4:
            argv[ai].kind = PROSCENIA_VAL_F32;
            argv[ai].as.f32 = *static_cast<float*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_R8:
            argv[ai].kind = PROSCENIA_VAL_F64;
            argv[ai].as.f64 = *static_cast<double*>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_VALUETYPE: {
            const uint32_t sz = cl.param_val_size[p];
            if (sz == 4) {
                argv[ai].kind = PROSCENIA_VAL_I32;
                std::memcpy(&argv[ai].as.i32, args[ai], 4);
            } else if (sz == 8) {
                argv[ai].kind = PROSCENIA_VAL_VEC2;
                std::memcpy(&argv[ai].as.v2, args[ai], 8);
            } else if (sz == 12) {
                argv[ai].kind = PROSCENIA_VAL_VEC3;
                std::memcpy(&argv[ai].as.v3, args[ai], 12);
            } else if (sz == 16) {
                argv[ai].kind = PROSCENIA_VAL_VEC4;
                std::memcpy(&argv[ai].as.v4, args[ai], 16);
            } else {
                argv[ai].kind = PROSCENIA_VAL_PTR;
                argv[ai].as.ptr = args[ai];
            }
            break;
        }
        case PROSCENIA_MONO_TYPE_PTR:
            argv[ai].kind = PROSCENIA_VAL_PTR;
            argv[ai].as.ptr = *static_cast<void**>(args[ai]);
            break;
        case PROSCENIA_MONO_TYPE_STRING: {
            MonoString* ms = *static_cast<MonoString**>(args[ai]);
            char* utf8 = ms ? impl->api.string_to_utf8(ms) : nullptr;
            if (utf8) temp_utf8.push_back(utf8);
            argv[ai].kind = PROSCENIA_VAL_UTF8_VIEW;
            argv[ai].as.utf8.data = utf8 ? utf8 : "";
            argv[ai].as.utf8.length = utf8 ? std::strlen(utf8) : 0u;
            break;
        }
        default: {
            MonoObject* mo = *static_cast<MonoObject**>(args[ai]);
            argv[ai].kind = PROSCENIA_VAL_OBJECT;
            argv[ai].as.obj = mo ? impl->objects.intern(mo) : PROSCENIA_VM_HANDLE_NULL;
            break;
        }
        }
    }

    // Translate GetComponentFastPath[_Injected](..., IntPtr oneFurtherThanResultValue):
    // bridge_icalls_core writes an opaque proscenia_vm_object_t handle to ((handle*)argv[2])[-1],
    // whereas Mono expects a raw MonoObject* in CastHelper<T>.t.
    MonoObject** fastpath_real_slot = nullptr;
    proscenia_vm_object_t fastpath_pair[2] = {PROSCENIA_VM_HANDLE_NULL, PROSCENIA_VM_HANDLE_NULL};
    if (entry->signature.find("GetComponentFastPath") != std::string::npos && total >= 3 &&
        argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr != nullptr) {
        fastpath_real_slot = reinterpret_cast<MonoObject**>(argv[2].as.ptr) - 1;
        argv[2].as.ptr = &fastpath_pair[1];
    }

    proscenia_value_t result{};
    result.kind = PROSCENIA_VAL_VOID;
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    const uint64_t icall_num = impl->icall_invokes.fetch_add(1, std::memory_order_relaxed) + 1u;
    static const bool trace_icalls = (std::getenv("PROSCENIA_TRACE_ICALLS") != nullptr);
    if (trace_icalls) {
        std::fprintf(stderr, "[ICALL#%llu] %s argc=%zu\n",
                     static_cast<unsigned long long>(icall_num), entry->signature.c_str(), total);
    }
    (void)entry->fn(entry->user_data, entry->host, static_cast<uint32_t>(total),
                    total ? argv.data() : nullptr, &result, &err);

    if (fastpath_real_slot) {
        *fastpath_real_slot =
            fastpath_pair[0] ? impl->objects.get(fastpath_pair[0]) : nullptr;
    }

    for (char* s : temp_utf8) {
        impl->api.g_free(s);
    }

    if (!ret || cl.ret_kind == PROSCENIA_MONO_TYPE_VOID) return;
    switch (cl.ret_kind) {
    case PROSCENIA_MONO_TYPE_BOOLEAN: {
        int32_t bv = 0;
        if (result.kind == PROSCENIA_VAL_BOOL) {
            bv = result.as.b != 0 ? 1 : 0;
        } else if (result.kind == PROSCENIA_VAL_I32 || result.kind == PROSCENIA_VAL_U32) {
            bv = result.as.i32 != 0 ? 1 : 0;
        } else if (result.kind == PROSCENIA_VAL_I64 || result.kind == PROSCENIA_VAL_U64) {
            bv = result.as.i64 != 0 ? 1 : 0;
        }
        *static_cast<ffi_arg*>(ret) = static_cast<ffi_arg>(bv);
        break;
    }
    case PROSCENIA_MONO_TYPE_I1:
    case PROSCENIA_MONO_TYPE_I2:
    case PROSCENIA_MONO_TYPE_I4:
        *static_cast<ffi_sarg*>(ret) = static_cast<ffi_sarg>(result.as.i32);
        break;
    case PROSCENIA_MONO_TYPE_U1:
    case PROSCENIA_MONO_TYPE_U2:
    case PROSCENIA_MONO_TYPE_CHAR:
    case PROSCENIA_MONO_TYPE_U4:
        *static_cast<ffi_arg*>(ret) = static_cast<ffi_arg>(result.as.u32);
        break;
    case PROSCENIA_MONO_TYPE_I8:
        *static_cast<ffi_sarg*>(ret) = static_cast<ffi_sarg>(result.as.i64);
        break;
    case PROSCENIA_MONO_TYPE_U8:
        *static_cast<ffi_arg*>(ret) = static_cast<ffi_arg>(result.as.u64);
        break;
    case PROSCENIA_MONO_TYPE_I:
        *static_cast<ffi_sarg*>(ret) =
            (result.kind == PROSCENIA_VAL_PTR)
                ? static_cast<ffi_sarg>(reinterpret_cast<intptr_t>(result.as.ptr))
                : static_cast<ffi_sarg>(result.as.i64);
        break;
    case PROSCENIA_MONO_TYPE_U:
        *static_cast<ffi_arg*>(ret) =
            (result.kind == PROSCENIA_VAL_PTR)
                ? static_cast<ffi_arg>(reinterpret_cast<uintptr_t>(result.as.ptr))
                : static_cast<ffi_arg>(result.as.u64);
        break;
    case PROSCENIA_MONO_TYPE_R4:
        *static_cast<float*>(ret) = result.as.f32;
        break;
    case PROSCENIA_MONO_TYPE_R8:
        *static_cast<double*>(ret) = result.as.f64;
        break;
    case PROSCENIA_MONO_TYPE_VALUETYPE:
        if (result.kind == PROSCENIA_VAL_BYTES && result.as.bytes.size > 0u &&
            result.as.bytes.size <= sizeof(result.as.bytes.data)) {
            const size_t ncpy = std::min<size_t>(cl.ret_val_size, result.as.bytes.size);
            if (ncpy > 0u) std::memcpy(ret, result.as.bytes.data, ncpy);
            if (cl.ret_val_size > ncpy) {
                std::memset(static_cast<uint8_t*>(ret) + ncpy, 0, cl.ret_val_size - ncpy);
            }
        } else if (cl.ret_val_size == 4) {
            *static_cast<ffi_sarg*>(ret) = static_cast<ffi_sarg>(result.as.i32);
        } else if (cl.ret_val_size == 8) {
            std::memcpy(ret, &result.as.v2, 8);
        } else if (cl.ret_val_size == 12) {
            std::memcpy(ret, &result.as.v3, 12);
        } else if (cl.ret_val_size == 16) {
            std::memcpy(ret, &result.as.v4, 16);
        } else if (cl.ret_val_size > 0) {
            std::memset(ret, 0, cl.ret_val_size);
        }
        break;
    case PROSCENIA_MONO_TYPE_PTR:
        *static_cast<void**>(ret) = result.as.ptr;
        break;
    case PROSCENIA_MONO_TYPE_STRING: {
        std::string s(result.as.utf8.data ? result.as.utf8.data : "", result.as.utf8.length);
        MonoString* ms =
            (result.kind == PROSCENIA_VAL_OBJECT)
                ? reinterpret_cast<MonoString*>(impl->objects.get(result.as.obj))
                : impl->api.string_new(impl->domain, s.c_str());
        *static_cast<MonoObject**>(ret) = reinterpret_cast<MonoObject*>(ms);
        break;
    }
    default:
        *static_cast<MonoObject**>(ret) =
            (result.kind == PROSCENIA_VAL_OBJECT) ? impl->objects.get(result.as.obj) : nullptr;
        break;
    }
}

MonoClass* find_class_with_nesting(const proscenia_mono_api_t& api, MonoImage* img,
                                   const std::string& ns, const std::string& cls_name) {
    if (!img || cls_name.empty()) return nullptr;
    size_t sep = cls_name.find_first_of("+/");
    if (sep == std::string::npos) {
        return api.class_from_name(img, ns.c_str(), cls_name.c_str());
    }
    std::string outer = cls_name.substr(0, sep);
    MonoClass* cur = api.class_from_name(img, ns.c_str(), outer.c_str());
    while (cur && sep != std::string::npos && api.class_get_nested_types) {
        size_t next = cls_name.find_first_of("+/", sep + 1);
        std::string part = (next == std::string::npos) ? cls_name.substr(sep + 1)
                                                       : cls_name.substr(sep + 1, next - sep - 1);
        MonoClass* found = nullptr;
        void* iter = nullptr;
        while (MonoClass* nt = api.class_get_nested_types(cur, &iter)) {
            const char* nn = api.class_get_name(nt);
            if (nn && part == nn) {
                found = nt;
                break;
            }
        }
        cur = found;
        sep = next;
    }
    return cur;
}

bool parse_icall_sig(const std::string& sig, std::string& out_ns, std::string& out_cls,
                     std::string& out_method) {
    const size_t sep = sig.find("::");
    if (sep == std::string::npos || sep == 0) return false;
    const std::string full_type = sig.substr(0, sep);
    std::string m = sig.substr(sep + 2);
    const size_t paren = m.find('(');
    if (paren != std::string::npos) m.resize(paren);
    if (m.empty()) return false;
    const size_t dot = full_type.rfind('.');
    if (dot == std::string::npos) {
        out_ns.clear();
        out_cls = full_type;
    } else {
        out_ns = full_type.substr(0, dot);
        out_cls = full_type.substr(dot + 1);
    }
    out_method = m;
    return true;
}

bool bind_icall_to_mono_locked(MonoHostImpl* impl, RegisteredIcall* entry,
                               MonoImage* only_image = nullptr) {
    if (!impl || !impl->initialized || !entry || entry->ffi) return false;
    if (!impl->api.signature_is_instance || !impl->api.signature_get_param_count ||
        !impl->api.signature_get_params || !impl->api.type_is_byref ||
        !impl->api.add_internal_call) {
        return false;
    }
    std::string ns, cls_name, method_name;
    if (!parse_icall_sig(entry->signature, ns, cls_name, method_name)) return false;

    MonoClass* found_cls = nullptr;
    auto search_img = [&](MonoImage* img) {
        if (!img || found_cls) return;
        MonoClass* k = find_class_with_nesting(impl->api, img, ns, cls_name);
        if (!k) return;
        if (impl->api.class_get_method_from_name(k, method_name.c_str(), -1)) {
            found_cls = k;
        }
    };
    if (only_image) {
        search_img(only_image);
    } else {
        std::vector<MonoImage*> snapshot;
        {
            std::lock_guard<std::mutex> lock(impl->img_mu);
            snapshot = impl->loaded_images;
        }
        for (MonoImage* img : snapshot) {
            search_img(img);
            if (found_cls) break;
        }
    }
    if (!found_cls) return false;

    std::vector<MonoMethod*> matches;
    if (impl->api.class_get_methods && impl->api.method_get_name) {
        void* iter = nullptr;
        while (MonoMethod* mm = impl->api.class_get_methods(found_cls, &iter)) {
            const char* mn = impl->api.method_get_name(mm);
            if (mn && method_name == mn) {
                matches.push_back(mm);
            }
        }
    } else if (MonoMethod* mm =
                   impl->api.class_get_method_from_name(found_cls, method_name.c_str(), -1)) {
        matches.push_back(mm);
    }
    if (matches.empty()) return false;

    if (impl->api.method_get_flags && matches.size() > 1u) {
        std::vector<MonoMethod*> icall_only;
        for (MonoMethod* mm : matches) {
            uint32_t iflags = 0;
            (void)impl->api.method_get_flags(mm, &iflags);
            if ((iflags & PROSCENIA_MONO_METHOD_IMPL_INTERNAL_CALL) != 0u) {
                icall_only.push_back(mm);
            }
        }
        if (!icall_only.empty()) {
            matches = std::move(icall_only);
        }
    }

    bool bound_any = false;
    for (MonoMethod* method : matches) {
        MonoMethodSignature* sig = impl->api.method_signature(method);
        if (!sig) continue;
        auto cl = std::make_unique<IcallClosure>();
        cl->is_instance = (impl->api.signature_is_instance(sig) != 0);
        MonoType* ret_type = impl->api.signature_get_return_type(sig);
        cl->ret_kind = effective_mono_kind(impl->api, ret_type, cl->ret_val_size);
        ffi_type* ret_ffi = mono_kind_to_ffi_type(cl->ret_kind, false, cl->ret_val_size);
        if (!ret_ffi) continue;

        if (cl->is_instance) {
            cl->arg_types.push_back(&ffi_type_pointer);
        }
        bool ok = true;
        void* iter = nullptr;
        while (MonoType* pt = impl->api.signature_get_params(sig, &iter)) {
            const bool byref = (impl->api.type_is_byref(pt) != 0);
            uint32_t vsz = 0;
            const int32_t kind = effective_mono_kind(impl->api, pt, vsz);
            ffi_type* ft = mono_kind_to_ffi_type(kind, byref, vsz);
            if (!ft) {
                ok = false;
                break;
            }
            cl->param_kinds.push_back(kind);
            cl->param_byref.push_back(byref);
            cl->param_val_size.push_back(vsz);
            cl->arg_types.push_back(ft);
        }
        if (!ok) continue;

        if (ffi_prep_cif(&cl->cif, FFI_DEFAULT_ABI,
                         static_cast<unsigned int>(cl->arg_types.size()), ret_ffi,
                         cl->arg_types.empty() ? nullptr : cl->arg_types.data()) != FFI_OK) {
            continue;
        }
        void* code_ptr = nullptr;
        cl->closure = static_cast<ffi_closure*>(ffi_closure_alloc(sizeof(ffi_closure), &code_ptr));
        if (!cl->closure || !code_ptr) continue;
        cl->code_ptr = code_ptr;
        if (ffi_prep_closure_loc(cl->closure, &cl->cif, mono_icall_ffi_trampoline, entry,
                                 code_ptr) != FFI_OK) {
            continue;
        }
        impl->api.add_internal_call(entry->signature.c_str(), code_ptr);
        if (!entry->ffi) {
            entry->ffi = std::move(cl);
        } else {
            impl->extra_closures.push_back(std::move(cl));
        }
        bound_any = true;
        break; // Mono keys internal calls by exact string name; bind first valid match cleanly.
    }
    return bound_any;
}

#endif

void bind_pending_icalls(MonoHostImpl* impl, MonoImage* new_image) {
#if defined(PROSCENIA_HAS_LIBFFI)
    if (!impl || !new_image) return;
    std::lock_guard<std::recursive_mutex> lock(impl->icall_mu);
    for (auto& kv : impl->icalls) {
        if (kv.second && !kv.second->ffi) {
            (void)bind_icall_to_mono_locked(impl, kv.second.get(), new_image);
        }
    }
#else
    (void)impl;
    (void)new_image;
#endif
}

void record_and_bind_loaded_image(MonoHostImpl* impl, MonoImage* img) {
    if (!impl || !img) return;
    bool inserted = false;
    {
        std::lock_guard<std::mutex> lock(impl->img_mu);
        if (std::find(impl->loaded_images.begin(), impl->loaded_images.end(), img) ==
            impl->loaded_images.end()) {
            impl->loaded_images.push_back(img);
            inserted = true;
        }
    }
    if (inserted) {
        bind_pending_icalls(impl, img);
    }
}

#if !defined(_WIN32)
void on_mono_assembly_load(MonoAssembly* assembly, void* user_data) {
    auto* impl = static_cast<MonoHostImpl*>(user_data);
    if (!impl || !impl->alive.load(std::memory_order_acquire) || !assembly) return;
    if (MonoImage* img = impl->api.assembly_get_image(assembly)) {
        record_and_bind_loaded_image(impl, img);
    }
}
#endif

proscenia_script_status_t mono_register_icall(proscenia_script_host_t* host,
                                              const char* signature_utf8, proscenia_icall_fn fn,
                                              void* user_data) {
    auto* impl = as_impl(host);
    if (!impl || !signature_utf8 || !fn) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    std::lock_guard<std::recursive_mutex> lock(impl->icall_mu);
    auto it = impl->icalls.find(signature_utf8);
    if (it != impl->icalls.end()) {
        it->second->host = host;
        it->second->fn = fn;
        it->second->user_data = user_data;
        return PROSCENIA_SCRIPT_OK;
    }
    auto entry = std::make_unique<RegisteredIcall>();
    entry->host = host;
    entry->impl = impl;
    entry->fn = fn;
    entry->user_data = user_data;
    entry->signature = signature_utf8;
    RegisteredIcall* ptr = entry.get();
    impl->icalls.emplace(signature_utf8, std::move(entry));
#if defined(PROSCENIA_HAS_LIBFFI)
    (void)bind_icall_to_mono_locked(impl, ptr);
#else
    (void)ptr;
#endif
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_invoke_icall(proscenia_script_host_t* host,
                                            const char* signature_utf8, uint32_t argc,
                                            const proscenia_value_t* argv,
                                            proscenia_value_t* out_result,
                                            proscenia_error_buf_t* out_err) {
    auto* impl = as_impl(host);
    if (!impl || !signature_utf8) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    proscenia_icall_fn fn = nullptr;
    void* user_data = nullptr;
    proscenia_script_host_t* cb_host = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->icall_mu);
        auto it = impl->icalls.find(signature_utf8);
        if (it == impl->icalls.end() || !it->second) {
            set_err(out_err, "icall not registered");
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        }
        fn = it->second->fn;
        user_data = it->second->user_data;
        cb_host = it->second->host;
    }
    impl->icall_invokes.fetch_add(1, std::memory_order_relaxed);
    return fn(user_data, cb_host, argc, argv, out_result, out_err);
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
        std::string resolved = assembly_name_utf8;
        auto try_path = [&](const fs::path& cand) -> bool {
            std::error_code ec;
            if (fs::is_regular_file(cand, ec)) {
                resolved = cand.string();
                return true;
            }
            return false;
        };
        const fs::path name_p(assembly_name_utf8);
        if (!name_p.is_absolute()) {
            const bool has_dll = (name_p.extension() == ".dll");
            const std::string with_ext =
                has_dll ? std::string(assembly_name_utf8) : (std::string(assembly_name_utf8) + ".dll");
            if (!impl->managed_dir.empty()) {
                (void)(try_path(fs::path(impl->managed_dir) / with_ext) ||
                       try_path(fs::path(impl->managed_dir) / assembly_name_utf8));
            }
            if (resolved == assembly_name_utf8 && !impl->bcl_dir.empty()) {
                (void)(try_path(fs::path(impl->bcl_dir) / with_ext) ||
                       try_path(fs::path(impl->bcl_dir) / assembly_name_utf8));
            }
        }
        MonoAssembly* a = impl->api.domain_assembly_open(impl->domain, resolved.c_str());
        if (!a) {
            set_err(out_err, "mono_domain_assembly_open failed");
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        }
        *out_assembly = impl->assemblies.intern(a);
        impl->loaded_assemblies.fetch_add(1, std::memory_order_relaxed);
        if (MonoImage* loaded_img = impl->api.assembly_get_image(a)) {
            record_and_bind_loaded_image(impl, loaded_img);
        }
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
    if (MonoImage* loaded_img = impl->api.assembly_get_image(a)) {
        record_and_bind_loaded_image(impl, loaded_img);
    }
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
    if (MonoImage* loaded_img = impl->api.assembly_get_image(a)) {
        record_and_bind_loaded_image(impl, loaded_img);
    }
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
    MonoMethod* m = nullptr;
    for (MonoClass* cur = k; cur && !m; cur = impl->api.class_get_parent(cur)) {
        m = impl->api.class_get_method_from_name(cur, method_name_utf8,
                                                 static_cast<int32_t>(param_count));
    }
    if (!m) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_method = impl->methods.intern(m);
    return PROSCENIA_SCRIPT_OK;
}

inline void safe_init_object(const MonoHostImpl* impl, MonoClass* k, MonoObject* obj) {
    if (!k || !obj) return;
    if (MonoMethod* ctor = impl->api.class_get_method_from_name(k, ".ctor", 0)) {
        // Avoid mono_runtime_object_init's hard assertion when a class (e.g.
        // UnityEngine.Material) lacks a zero-arg constructor; invoke only if found.
        MonoObject* exc = nullptr;
        (void)impl->api.runtime_invoke(ctor, obj, nullptr, &exc);
    }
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
        bool formatted = false;
        if (impl->api.object_to_string) {
            MonoObject* str_exc = nullptr;
            if (MonoString* es = impl->api.object_to_string(exc, &str_exc); es && !str_exc) {
                if (char* utf8 = impl->api.string_to_utf8(es)) {
                    set_err(out_err, utf8);
                    impl->api.g_free(utf8);
                    formatted = true;
                }
            }
        }
        if (!formatted) {
            set_err(out_err, "managed exception thrown inside Mono runtime_invoke");
        }
        return PROSCENIA_SCRIPT_ERR_EXCEPTION;
    }
    if (out_result) {
        std::memset(out_result, 0, sizeof(*out_result));
        out_result->kind = PROSCENIA_VAL_VOID;
        if (ret) {
            MonoMethodSignature* sig = impl->api.method_signature(method);
            MonoType* rt = sig ? impl->api.signature_get_return_type(sig) : nullptr;
            const int32_t tk = rt ? impl->api.type_get_type(rt) : PROSCENIA_MONO_TYPE_OBJECT;
            switch (tk) {
            case PROSCENIA_MONO_TYPE_VOID:
                out_result->kind = PROSCENIA_VAL_VOID;
                break;
            case PROSCENIA_MONO_TYPE_BOOLEAN: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_BOOL;
                out_result->as.b = unboxed ? (*static_cast<uint8_t*>(unboxed) != 0) : 0;
                break;
            }
            case PROSCENIA_MONO_TYPE_I1: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_I32;
                out_result->as.i32 = unboxed ? *static_cast<int8_t*>(unboxed) : 0;
                break;
            }
            case PROSCENIA_MONO_TYPE_U1: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_U32;
                out_result->as.u32 = unboxed ? *static_cast<uint8_t*>(unboxed) : 0u;
                break;
            }
            case PROSCENIA_MONO_TYPE_I2: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_I32;
                out_result->as.i32 = unboxed ? *static_cast<int16_t*>(unboxed) : 0;
                break;
            }
            case PROSCENIA_MONO_TYPE_U2:
            case PROSCENIA_MONO_TYPE_CHAR: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_U32;
                out_result->as.u32 = unboxed ? *static_cast<uint16_t*>(unboxed) : 0u;
                break;
            }
            case PROSCENIA_MONO_TYPE_I4: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_I32;
                out_result->as.i32 = unboxed ? *static_cast<int32_t*>(unboxed) : 0;
                break;
            }
            case PROSCENIA_MONO_TYPE_U4: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_U32;
                out_result->as.u32 = unboxed ? *static_cast<uint32_t*>(unboxed) : 0u;
                break;
            }
            case PROSCENIA_MONO_TYPE_I8: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_I64;
                out_result->as.i64 = unboxed ? *static_cast<int64_t*>(unboxed) : 0;
                break;
            }
            case PROSCENIA_MONO_TYPE_U8: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_U64;
                out_result->as.u64 = unboxed ? *static_cast<uint64_t*>(unboxed) : 0u;
                break;
            }
            case PROSCENIA_MONO_TYPE_R4: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_F32;
                out_result->as.f32 = unboxed ? *static_cast<float*>(unboxed) : 0.0f;
                break;
            }
            case PROSCENIA_MONO_TYPE_R8: {
                void* unboxed = impl->api.object_unbox(ret);
                out_result->kind = PROSCENIA_VAL_F64;
                out_result->as.f64 = unboxed ? *static_cast<double*>(unboxed) : 0.0;
                break;
            }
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
    if (val) {
        MonoType* ft = impl->api.field_get_type(f);
        const int32_t tk = ft ? impl->api.type_get_type(ft) : PROSCENIA_MONO_TYPE_I;
        if (tk == PROSCENIA_MONO_TYPE_CLASS || tk == PROSCENIA_MONO_TYPE_OBJECT ||
            tk == PROSCENIA_MONO_TYPE_STRING || tk == PROSCENIA_MONO_TYPE_SZARRAY ||
            tk == PROSCENIA_MONO_TYPE_GENERICINST) {
            const proscenia_vm_object_t vh =
                impl->objects.intern(reinterpret_cast<MonoObject*>(val));
            *out_ptr_value = reinterpret_cast<void*>(static_cast<uintptr_t>(vh));
            return PROSCENIA_SCRIPT_OK;
        }
    }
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
    safe_init_object(impl, k, obj);
    *out_object = impl->objects.intern(obj);
    return PROSCENIA_SCRIPT_OK;
}

inline void set_field_ref_object(const MonoHostImpl* impl, MonoObject* obj, MonoClassField* f,
                                 MonoObject* val) {
    if (impl->api.field_set_value_object) {
        impl->api.field_set_value_object(impl->domain, obj, f, val);
    } else {
        impl->api.field_set_value(obj, f, val);
    }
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
    set_field_ref_object(impl, obj, f, val);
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

void ensure_unity_meta_classes(MonoHostImpl* impl) {
    if (!impl || impl->unity_meta_resolved) return;
    std::vector<MonoImage*> snapshot;
    {
        std::lock_guard<std::mutex> lock(impl->img_mu);
        snapshot = impl->loaded_images;
    }
    if (snapshot.empty()) return;
    for (MonoImage* img : snapshot) {
        if (!img) continue;
        if (!impl->cls_unity_object) {
            impl->cls_unity_object = impl->api.class_from_name(img, "UnityEngine", "Object");
        }
        if (!impl->cls_serialize_field) {
            impl->cls_serialize_field =
                impl->api.class_from_name(img, "UnityEngine", "SerializeField");
        }
        if (!impl->cls_serialize_ref) {
            impl->cls_serialize_ref =
                impl->api.class_from_name(img, "UnityEngine", "SerializeReference");
        }
    }
    if (impl->cls_unity_object && impl->cls_serialize_field) {
        impl->unity_meta_resolved = true;
    }
}

bool is_unity_serialization_base_stop(const proscenia_mono_api_t& api, MonoClass* k) {
    if (!k) return true;
    const char* name = api.class_get_name(k);
    const char* ns = api.class_get_namespace ? api.class_get_namespace(k) : "";
    if (!name) return true;
    if (!ns) ns = "";
    if (std::strcmp(ns, "System") == 0 &&
        (std::strcmp(name, "Object") == 0 || std::strcmp(name, "ValueType") == 0)) {
        return true;
    }
    if (std::strcmp(ns, "UnityEngine") == 0 &&
        (std::strcmp(name, "Object") == 0 || std::strcmp(name, "ScriptableObject") == 0 ||
         std::strcmp(name, "MonoBehaviour") == 0 || std::strcmp(name, "Behaviour") == 0 ||
         std::strcmp(name, "Component") == 0)) {
        return true;
    }
    return false;
}

bool is_builtin_unity_struct(const proscenia_mono_api_t& api, MonoClass* k) {
    if (!k || !api.class_get_namespace) return false;
    const char* ns = api.class_get_namespace(k);
    const char* name = api.class_get_name(k);
    if (!ns || !name || std::strcmp(ns, "UnityEngine") != 0) return false;
    return std::strcmp(name, "Vector2") == 0 || std::strcmp(name, "Vector3") == 0 ||
           std::strcmp(name, "Vector4") == 0 || std::strcmp(name, "Quaternion") == 0 ||
           std::strcmp(name, "Color") == 0 || std::strcmp(name, "Color32") == 0 ||
           std::strcmp(name, "Rect") == 0 || std::strcmp(name, "RectInt") == 0 ||
           std::strcmp(name, "Vector2Int") == 0 || std::strcmp(name, "Vector3Int") == 0 ||
           std::strcmp(name, "LayerMask") == 0 || std::strcmp(name, "Bounds") == 0 ||
           std::strcmp(name, "BoundsInt") == 0 || std::strcmp(name, "Matrix4x4") == 0;
}

bool is_builtin_unity_private_serialized_struct(const proscenia_mono_api_t& api, MonoClass* k) {
    if (!k || !api.class_get_namespace) return false;
    const char* ns = api.class_get_namespace(k);
    const char* name = api.class_get_name(k);
    if (!ns || !name || std::strcmp(ns, "UnityEngine") != 0) return false;
    return std::strcmp(name, "Rect") == 0 || std::strcmp(name, "RectInt") == 0 ||
           std::strcmp(name, "Vector2Int") == 0 || std::strcmp(name, "Vector3Int") == 0 ||
           std::strcmp(name, "LayerMask") == 0 || std::strcmp(name, "Bounds") == 0 ||
           std::strcmp(name, "BoundsInt") == 0;
}

bool is_mono_list_generic(const proscenia_mono_api_t& api, MonoClass* k,
                          MonoClass** out_elem_cls) {
    if (!k || !api.unity_class_get_generic_type_definition ||
        !api.unity_class_get_generic_argument_count || !api.unity_class_get_generic_argument_at ||
        !api.class_get_namespace) {
        return false;
    }
    MonoClass* gdef = api.unity_class_get_generic_type_definition(k);
    if (!gdef) return false;
    const char* ns = api.class_get_namespace(gdef);
    const char* name = api.class_get_name(gdef);
    if (ns && name && std::strcmp(ns, "System.Collections.Generic") == 0 &&
        std::strcmp(name, "List`1") == 0 && api.unity_class_get_generic_argument_count(k) == 1u) {
        if (out_elem_cls) *out_elem_cls = api.unity_class_get_generic_argument_at(k, 0u);
        return true;
    }
    return false;
}

void classify_mono_class_full(MonoHostImpl* impl, MonoClass* klass,
                              proscenia_field_kind_t& out_kind, uint32_t& out_scalar_size,
                              proscenia_vm_class_t& out_class) {
    out_kind = PROSCENIA_FIELD_UNSUPPORTED;
    out_scalar_size = 0;
    out_class = PROSCENIA_VM_HANDLE_NULL;
    if (!klass) return;
    const auto& api = impl->api;
    if (api.class_is_delegate && api.class_is_delegate(klass)) return;
    if (api.unity_class_is_interface && api.unity_class_is_interface(klass)) return;
    if (api.class_is_enum && api.class_enum_basetype && api.class_is_enum(klass)) {
        MonoType* bt = api.class_enum_basetype(klass);
        const int32_t et = bt ? api.type_get_type(bt) : PROSCENIA_MONO_TYPE_I4;
        switch (et) {
        case PROSCENIA_MONO_TYPE_I1: out_kind = PROSCENIA_FIELD_I8; out_scalar_size = 1; break;
        case PROSCENIA_MONO_TYPE_U1: out_kind = PROSCENIA_FIELD_U8; out_scalar_size = 1; break;
        case PROSCENIA_MONO_TYPE_I2: out_kind = PROSCENIA_FIELD_I16; out_scalar_size = 2; break;
        case PROSCENIA_MONO_TYPE_U2: out_kind = PROSCENIA_FIELD_U16; out_scalar_size = 2; break;
        case PROSCENIA_MONO_TYPE_I4: out_kind = PROSCENIA_FIELD_I32; out_scalar_size = 4; break;
        case PROSCENIA_MONO_TYPE_U4: out_kind = PROSCENIA_FIELD_U32; out_scalar_size = 4; break;
        case PROSCENIA_MONO_TYPE_I8: out_kind = PROSCENIA_FIELD_I64; out_scalar_size = 8; break;
        case PROSCENIA_MONO_TYPE_U8: out_kind = PROSCENIA_FIELD_U64; out_scalar_size = 8; break;
        default: out_kind = PROSCENIA_FIELD_I32; out_scalar_size = 4; break;
        }
        out_class = impl->classes.intern(klass);
        return;
    }
    if (impl->cls_unity_object && api.class_is_subclass_of(klass, impl->cls_unity_object, 1)) {
        out_kind = PROSCENIA_FIELD_UNITY_OBJECT;
        out_class = impl->classes.intern(klass);
        return;
    }
    if (is_builtin_unity_struct(api, klass)) {
        out_kind = PROSCENIA_FIELD_SERIALIZABLE_VALUE;
        out_class = impl->classes.intern(klass);
        return;
    }
    const char* ns = api.class_get_namespace ? api.class_get_namespace(klass) : "";
    const char* name = api.class_get_name(klass);
    if (!ns) ns = "";
    if (!name) name = "";
    if (std::strcmp(ns, "UnityEngine") == 0 &&
        (std::strcmp(name, "AnimationCurve") == 0 || std::strcmp(name, "Gradient") == 0)) {
        out_kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
        out_class = impl->classes.intern(klass);
        return;
    }
    if (std::strcmp(ns, "System") == 0 && std::strcmp(name, "String") == 0) {
        out_kind = PROSCENIA_FIELD_STRING;
        return;
    }
    if (std::strcmp(ns, "System") == 0) {
        if (std::strcmp(name, "Boolean") == 0) { out_kind = PROSCENIA_FIELD_BOOL; out_scalar_size = 1; return; }
        if (std::strcmp(name, "SByte") == 0) { out_kind = PROSCENIA_FIELD_I8; out_scalar_size = 1; return; }
        if (std::strcmp(name, "Byte") == 0) { out_kind = PROSCENIA_FIELD_U8; out_scalar_size = 1; return; }
        if (std::strcmp(name, "Int16") == 0) { out_kind = PROSCENIA_FIELD_I16; out_scalar_size = 2; return; }
        if (std::strcmp(name, "UInt16") == 0) { out_kind = PROSCENIA_FIELD_U16; out_scalar_size = 2; return; }
        if (std::strcmp(name, "Char") == 0) { out_kind = PROSCENIA_FIELD_CHAR; out_scalar_size = 2; return; }
        if (std::strcmp(name, "Int32") == 0) { out_kind = PROSCENIA_FIELD_I32; out_scalar_size = 4; return; }
        if (std::strcmp(name, "UInt32") == 0) { out_kind = PROSCENIA_FIELD_U32; out_scalar_size = 4; return; }
        if (std::strcmp(name, "Int64") == 0) { out_kind = PROSCENIA_FIELD_I64; out_scalar_size = 8; return; }
        if (std::strcmp(name, "UInt64") == 0) { out_kind = PROSCENIA_FIELD_U64; out_scalar_size = 8; return; }
        if (std::strcmp(name, "Single") == 0) { out_kind = PROSCENIA_FIELD_F32; out_scalar_size = 4; return; }
        if (std::strcmp(name, "Double") == 0) { out_kind = PROSCENIA_FIELD_F64; out_scalar_size = 8; return; }
        return;
    }
    if (std::strncmp(ns, "System.", 7) == 0) return;
    if (api.class_get_flags &&
        (api.class_get_flags(klass) & PROSCENIA_MONO_TYPE_ATTR_SERIALIZABLE) != 0u) {
        out_kind = api.class_is_valuetype(klass) ? PROSCENIA_FIELD_SERIALIZABLE_VALUE
                                                 : PROSCENIA_FIELD_SERIALIZABLE_CLASS;
        out_class = impl->classes.intern(klass);
    }
}

void classify_mono_type_full(MonoHostImpl* impl, MonoType* type, proscenia_field_kind_t& out_kind,
                             uint32_t& out_scalar_size, proscenia_vm_class_t& out_class) {
    out_kind = PROSCENIA_FIELD_UNSUPPORTED;
    out_scalar_size = 0;
    out_class = PROSCENIA_VM_HANDLE_NULL;
    if (!type) return;
    const auto& api = impl->api;
    const int32_t tk = api.type_get_type(type);
    switch (tk) {
    case PROSCENIA_MONO_TYPE_BOOLEAN: out_kind = PROSCENIA_FIELD_BOOL; out_scalar_size = 1; return;
    case PROSCENIA_MONO_TYPE_I1: out_kind = PROSCENIA_FIELD_I8; out_scalar_size = 1; return;
    case PROSCENIA_MONO_TYPE_U1: out_kind = PROSCENIA_FIELD_U8; out_scalar_size = 1; return;
    case PROSCENIA_MONO_TYPE_I2: out_kind = PROSCENIA_FIELD_I16; out_scalar_size = 2; return;
    case PROSCENIA_MONO_TYPE_U2: out_kind = PROSCENIA_FIELD_U16; out_scalar_size = 2; return;
    case PROSCENIA_MONO_TYPE_CHAR: out_kind = PROSCENIA_FIELD_CHAR; out_scalar_size = 2; return;
    case PROSCENIA_MONO_TYPE_I4: out_kind = PROSCENIA_FIELD_I32; out_scalar_size = 4; return;
    case PROSCENIA_MONO_TYPE_U4: out_kind = PROSCENIA_FIELD_U32; out_scalar_size = 4; return;
    case PROSCENIA_MONO_TYPE_I8: out_kind = PROSCENIA_FIELD_I64; out_scalar_size = 8; return;
    case PROSCENIA_MONO_TYPE_U8: out_kind = PROSCENIA_FIELD_U64; out_scalar_size = 8; return;
    case PROSCENIA_MONO_TYPE_R4: out_kind = PROSCENIA_FIELD_F32; out_scalar_size = 4; return;
    case PROSCENIA_MONO_TYPE_R8: out_kind = PROSCENIA_FIELD_F64; out_scalar_size = 8; return;
    case PROSCENIA_MONO_TYPE_STRING: out_kind = PROSCENIA_FIELD_STRING; return;
    default: break;
    }
    if (MonoClass* k = api.class_from_mono_type(type)) {
        classify_mono_class_full(impl, k, out_kind, out_scalar_size, out_class);
    }
}

proscenia_script_status_t mono_get_serializable_fields(proscenia_script_host_t* host,
                                                       proscenia_vm_class_t klass_h,
                                                       proscenia_field_desc_t* out_fields,
                                                       size_t max_fields, size_t* out_count) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || !out_count) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    *out_count = 0;
    MonoClass* root = impl->classes.get(klass_h);
    if (!root) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;

    const auto& api = impl->api;
    const bool rich_reflection = (api.class_get_namespace != nullptr);
    if (rich_reflection) {
        ensure_unity_meta_classes(impl);
    }

    std::vector<MonoClass*> chain;
    for (MonoClass* c = root; c; c = api.class_get_parent(c)) {
        if (rich_reflection && is_unity_serialization_base_stop(api, c)) break;
        chain.push_back(c);
    }
    std::reverse(chain.begin(), chain.end());

    size_t count = 0;
    for (MonoClass* c : chain) {
        const bool is_builtin_fields =
            rich_reflection && is_builtin_unity_private_serialized_struct(api, c);
        void* iter = nullptr;
        while (MonoClassField* f = api.class_get_fields(c, &iter)) {
            const uint32_t flags = api.field_get_flags(f);
            if ((flags & PROSCENIA_MONO_FIELD_ATTR_STATIC) != 0u ||
                (flags & PROSCENIA_MONO_FIELD_ATTR_LITERAL) != 0u) {
                continue;
            }
            const char* name = api.field_get_name(f);
            MonoType* ftype = api.field_get_type(f);
            if (!name || !ftype) continue;

            if (!rich_reflection) {
                // Minimal stub fallback when optional reflection symbols are absent.
                uint32_t scalar_size = 0;
                proscenia_field_kind_t elem = PROSCENIA_FIELD_UNSUPPORTED;
                const proscenia_field_kind_t fk =
                    classify_mono_type(api, ftype, scalar_size, elem);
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
                        MonoClass* vk = api.class_from_mono_type(ftype);
                        d.value_class = vk ? impl->classes.intern(vk) : PROSCENIA_VM_HANDLE_NULL;
                    }
                    out_fields[count] = d;
                }
                ++count;
                continue;
            }

            if ((flags & PROSCENIA_MONO_FIELD_ATTR_INIT_ONLY) != 0u ||
                (flags & PROSCENIA_MONO_FIELD_ATTR_NOT_SERIALIZED) != 0u) {
                continue;
            }
            const bool is_public =
                (flags & PROSCENIA_MONO_FIELD_ATTR_ACCESS_MASK) == PROSCENIA_MONO_FIELD_ATTR_PUBLIC;
            bool has_ser_field = false;
            bool has_ser_ref = false;
            if (api.custom_attrs_from_field && api.custom_attrs_has_attr && api.custom_attrs_free &&
                (impl->cls_serialize_field || impl->cls_serialize_ref)) {
                if (MonoCustomAttrInfo* ainfo = api.custom_attrs_from_field(c, f)) {
                    if (impl->cls_serialize_field) {
                        has_ser_field =
                            api.custom_attrs_has_attr(ainfo, impl->cls_serialize_field) != 0;
                    }
                    if (impl->cls_serialize_ref) {
                        has_ser_ref =
                            api.custom_attrs_has_attr(ainfo, impl->cls_serialize_ref) != 0;
                    }
                    api.custom_attrs_free(ainfo);
                }
            }
            if (!is_builtin_fields && !is_public && !has_ser_field && !has_ser_ref) {
                continue;
            }

            proscenia_field_desc_t d{};
            d.name = name;
            d.field_id = impl->intern_field(f, name);
            d.is_serialize_reference = has_ser_ref ? 1u : 0u;

            const int32_t tk = api.type_get_type(ftype);
            MonoClass* fcls = api.class_from_mono_type(ftype);
            if (has_ser_ref) {
                if (tk == PROSCENIA_MONO_TYPE_SZARRAY && fcls && api.class_get_element_class) {
                    d.kind = PROSCENIA_FIELD_ARRAY;
                    d.elem_kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                    MonoClass* ec = api.class_get_element_class(fcls);
                    d.value_class = ec ? impl->classes.intern(ec) : PROSCENIA_VM_HANDLE_NULL;
                } else {
                    MonoClass* list_elem = nullptr;
                    if (is_mono_list_generic(api, fcls, &list_elem)) {
                        d.kind = PROSCENIA_FIELD_LIST;
                        d.elem_kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                        d.value_class =
                            list_elem ? impl->classes.intern(list_elem) : PROSCENIA_VM_HANDLE_NULL;
                    } else {
                        d.kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                        d.value_class = fcls ? impl->classes.intern(fcls) : PROSCENIA_VM_HANDLE_NULL;
                    }
                }
            } else if (tk == PROSCENIA_MONO_TYPE_SZARRAY && fcls && api.class_get_element_class) {
                MonoClass* ec = api.class_get_element_class(fcls);
                if (!ec || (api.unity_class_is_interface && api.unity_class_is_interface(ec))) {
                    continue;
                }
                d.kind = PROSCENIA_FIELD_ARRAY;
                classify_mono_class_full(impl, ec, d.elem_kind, d.scalar_size, d.value_class);
                if (d.elem_kind == PROSCENIA_FIELD_UNSUPPORTED) continue;
            } else {
                MonoClass* list_elem = nullptr;
                if (is_mono_list_generic(api, fcls, &list_elem) && list_elem) {
                    if (api.unity_class_is_interface && api.unity_class_is_interface(list_elem)) {
                        continue;
                    }
                    d.kind = PROSCENIA_FIELD_LIST;
                    classify_mono_class_full(impl, list_elem, d.elem_kind, d.scalar_size,
                                             d.value_class);
                    if (d.elem_kind == PROSCENIA_FIELD_UNSUPPORTED) continue;
                } else {
                    classify_mono_type_full(impl, ftype, d.kind, d.scalar_size, d.value_class);
                    if (d.kind == PROSCENIA_FIELD_UNSUPPORTED) continue;
                }
            }

            if (out_fields && count < max_fields) {
                out_fields[count] = d;
            }
            ++count;
        }
    }
    *out_count = count;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t mono_set_field_list_or_array(proscenia_script_host_t* host,
                                                       proscenia_vm_object_t obj_h,
                                                       uint32_t field_id,
                                                       proscenia_field_kind_t container_kind,
                                                       proscenia_vm_class_t elem_class_h,
                                                       proscenia_field_kind_t elem_kind,
                                                       const proscenia_value_t* elements,
                                                       size_t element_count) {
    auto* impl = as_impl(host);
    if (!impl || !impl->initialized || obj_h == PROSCENIA_VM_HANDLE_NULL || field_id == 0) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    MonoObject* obj = impl->objects.get(obj_h);
    MonoClassField* f = impl->lookup_field(field_id);
    if (!obj || !f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;

    const auto& api = impl->api;
    MonoClass* elem_klass = elem_class_h ? impl->classes.get(elem_class_h) : nullptr;
    if (!elem_klass) {
        switch (elem_kind) {
        case PROSCENIA_FIELD_BOOL: elem_klass = api.get_boolean_class ? api.get_boolean_class() : nullptr; break;
        case PROSCENIA_FIELD_I8: elem_klass = api.get_sbyte_class ? api.get_sbyte_class() : nullptr; break;
        case PROSCENIA_FIELD_U8: elem_klass = api.get_byte_class(); break;
        case PROSCENIA_FIELD_I16: elem_klass = api.get_int16_class ? api.get_int16_class() : nullptr; break;
        case PROSCENIA_FIELD_U16: elem_klass = api.get_uint16_class ? api.get_uint16_class() : nullptr; break;
        case PROSCENIA_FIELD_CHAR: elem_klass = api.get_char_class ? api.get_char_class() : nullptr; break;
        case PROSCENIA_FIELD_I32: elem_klass = api.get_int32_class ? api.get_int32_class() : nullptr; break;
        case PROSCENIA_FIELD_U32: elem_klass = api.get_uint32_class ? api.get_uint32_class() : nullptr; break;
        case PROSCENIA_FIELD_I64: elem_klass = api.get_int64_class ? api.get_int64_class() : nullptr; break;
        case PROSCENIA_FIELD_U64: elem_klass = api.get_uint64_class ? api.get_uint64_class() : nullptr; break;
        case PROSCENIA_FIELD_F32: elem_klass = api.get_single_class(); break;
        case PROSCENIA_FIELD_F64: elem_klass = api.get_double_class ? api.get_double_class() : nullptr; break;
        case PROSCENIA_FIELD_STRING: elem_klass = api.get_string_class(); break;
        default: break;
        }
    }
    if (!elem_klass) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    MonoArray* arr = api.array_new(impl->domain, elem_klass, element_count);
    if (!arr) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    MonoClass* arr_cls = api.object_get_class(reinterpret_cast<MonoObject*>(arr));
    const int32_t esz_i = api.class_array_element_size ? api.class_array_element_size(elem_klass)
                          : (arr_cls ? api.array_element_size(arr_cls) : 0);
    if (esz_i <= 0 && element_count > 0) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    const size_t esz = esz_i > 0 ? static_cast<size_t>(esz_i) : 0u;

    for (size_t i = 0; i < element_count; ++i) {
        char* dst = api.array_addr_with_size(arr, esz_i, i);
        if (!dst) continue;
        const auto& v = elements[i];
        if (elem_kind == PROSCENIA_FIELD_STRING) {
            std::string s((v.kind == PROSCENIA_VAL_UTF8_VIEW && v.as.utf8.data) ? v.as.utf8.data : "",
                          (v.kind == PROSCENIA_VAL_UTF8_VIEW) ? v.as.utf8.length : 0u);
            MonoString* ms = api.string_new(impl->domain, s.c_str());
            std::memcpy(dst, &ms, sizeof(ms));
        } else if (elem_kind == PROSCENIA_FIELD_UNITY_OBJECT ||
                   elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
            MonoObject* eo = (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj)
                                 ? impl->objects.get(v.as.obj)
                                 : nullptr;
            std::memcpy(dst, &eo, sizeof(eo));
        } else if (elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
            if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj) {
                if (MonoObject* eo = impl->objects.get(v.as.obj)) {
                    if (void* unboxed = api.object_unbox(eo)) {
                        std::memcpy(dst, unboxed, esz);
                    }
                }
            }
        } else {
            uint64_t raw = v.as.u64;
            std::memcpy(dst, &raw, std::min(esz, sizeof(raw)));
        }
    }

    if (container_kind == PROSCENIA_FIELD_ARRAY) {
        set_field_ref_object(impl, obj, f, reinterpret_cast<MonoObject*>(arr));
        return PROSCENIA_SCRIPT_OK;
    }

    MonoType* ftype = api.field_get_type(f);
    MonoClass* list_cls = ftype ? api.class_from_mono_type(ftype) : nullptr;
    if (!list_cls) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    MonoObject* list_obj = api.object_new(impl->domain, list_cls);
    if (!list_obj) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    if (MonoClassField* f_items = api.class_get_field_from_name(list_cls, "_items")) {
        set_field_ref_object(impl, list_obj, f_items, reinterpret_cast<MonoObject*>(arr));
    }
    if (MonoClassField* f_size = api.class_get_field_from_name(list_cls, "_size")) {
        int32_t sz = static_cast<int32_t>(element_count);
        api.field_set_value(list_obj, f_size, &sz);
    }
    if (MonoClassField* f_ver = api.class_get_field_from_name(list_cls, "_version")) {
        int32_t ver = 0;
        api.field_set_value(list_obj, f_ver, &ver);
    }
    set_field_ref_object(impl, obj, f, list_obj);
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
        if (data_size >= sizeof(proscenia_utf8_view_t)) {
            const auto* uv = static_cast<const proscenia_utf8_view_t*>(data_ptr);
            std::string s(uv->data ? uv->data : "", uv->length);
            MonoString* ms = impl->api.string_new(impl->domain, s.c_str());
            set_field_ref_object(impl, obj, f, reinterpret_cast<MonoObject*>(ms));
            return PROSCENIA_SCRIPT_OK;
        }
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (kind == PROSCENIA_FIELD_UNITY_OBJECT || kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS ||
        kind == PROSCENIA_FIELD_ARRAY || kind == PROSCENIA_FIELD_LIST) {
        proscenia_vm_object_t vh = PROSCENIA_VM_HANDLE_NULL;
        if (data_size >= sizeof(vh)) std::memcpy(&vh, data_ptr, sizeof(vh));
        MonoObject* vo = vh ? impl->objects.get(vh) : nullptr;
        set_field_ref_object(impl, obj, f, vo);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
        proscenia_vm_object_t boxed = PROSCENIA_VM_HANDLE_NULL;
        if (data_size >= sizeof(boxed)) std::memcpy(&boxed, data_ptr, sizeof(boxed));
        if (boxed == PROSCENIA_VM_HANDLE_NULL) return PROSCENIA_SCRIPT_OK;
        MonoObject* bo = impl->objects.get(boxed);
        if (!bo) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        void* unboxed = impl->api.object_unbox(bo);
        if (!unboxed) return PROSCENIA_SCRIPT_ERR_INTERNAL;
        impl->api.field_set_value(obj, f, unboxed);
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
    if (!impl || !impl->initialized || !out_buf) {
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
        if (out_size) *out_size = sizeof(vh);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
        if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
        MonoType* ft = impl->api.field_get_type(f);
        MonoClass* vk = ft ? impl->api.class_from_mono_type(ft) : nullptr;
        if (!vk) return PROSCENIA_SCRIPT_ERR_INTERNAL;
        MonoObject* boxed = impl->api.object_new(impl->domain, vk);
        if (!boxed) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
        void* unboxed = impl->api.object_unbox(boxed);
        if (!unboxed) return PROSCENIA_SCRIPT_ERR_INTERNAL;
        impl->api.field_get_value(obj, f, unboxed);
        proscenia_vm_object_t vh = impl->objects.intern(boxed);
        std::memcpy(out_buf, &vh, sizeof(vh));
        if (out_size) *out_size = sizeof(vh);
        return PROSCENIA_SCRIPT_OK;
    }
    MonoType* ft = impl->api.field_get_type(f);
    int32_t align = 0;
    const int32_t sz = ft ? impl->api.type_size(ft, &align) : 0;
    if (sz <= 0 || static_cast<size_t>(sz) > buf_size) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    impl->api.field_get_value(obj, f, out_buf);
    if (out_size) *out_size = static_cast<size_t>(sz);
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
    if (items) {
        for (size_t i = 0; i < count; ++i) {
            MonoObject* item = items[i] ? impl->objects.get(items[i]) : nullptr;
            char* slot =
                impl->api.array_addr_with_size(arr, static_cast<int32_t>(sizeof(void*)), i);
            if (slot) std::memcpy(slot, &item, sizeof(item));
        }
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
    if (ft) {
        const int32_t tk = impl->api.type_get_type(ft);
        if (tk == PROSCENIA_MONO_TYPE_CLASS || tk == PROSCENIA_MONO_TYPE_OBJECT ||
            tk == PROSCENIA_MONO_TYPE_STRING || tk == PROSCENIA_MONO_TYPE_SZARRAY ||
            tk == PROSCENIA_MONO_TYPE_GENERICINST) {
            if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            MonoObject* vo = nullptr;
            impl->api.field_get_value(obj, f, &vo);
            const proscenia_vm_object_t vh =
                vo ? impl->objects.intern(vo) : PROSCENIA_VM_HANDLE_NULL;
            std::memcpy(out_buf, &vh, sizeof(vh));
            *out_size = sizeof(vh);
            return PROSCENIA_SCRIPT_OK;
        }
    }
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
    mono_set_field_list_or_array,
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

extern "C" void proscenia_mono_set_image_decoder(proscenia_mono_image_decode_fn fn) {
    g_mono_image_decoder.store(fn, std::memory_order_release);
}

extern "C" void proscenia_mono_set_opus_decoder(const proscenia_mono_opus_ops_t* ops) {
    std::lock_guard<std::mutex> lock(g_mono_opus_mu);
    if (ops) {
        g_mono_opus_ops = *ops;
    } else {
        std::memset(&g_mono_opus_ops, 0, sizeof(g_mono_opus_ops));
    }
}

extern "C" void proscenia_mono_set_steamworks_provider(
    const proscenia_steamworks_provider_t* provider, const char* dylib_path_utf8) {
    std::lock_guard<std::mutex> lock(g_mono_steam_mu);
    if (provider && provider->abi_version == PROSCENIA_STEAMWORKS_PROVIDER_ABI_VERSION &&
        provider->struct_size >= sizeof(proscenia_steamworks_provider_t)) {
        g_mono_steam_provider = *provider;
        g_mono_steam_dylib_path = (dylib_path_utf8 && dylib_path_utf8[0]) ? dylib_path_utf8 : "";
    } else {
        std::memset(&g_mono_steam_provider, 0, sizeof(g_mono_steam_provider));
        g_mono_steam_dylib_path.clear();
    }
}

#if defined(_WIN32)
#define PROSCENIA_MONO_EXPORT __declspec(dllexport)
#else
#define PROSCENIA_MONO_EXPORT __attribute__((visibility("default"), used))
#endif

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_win32_zero(void) { return 0; }
extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_win32_one(void) { return 1; }
extern "C" PROSCENIA_MONO_EXPORT void proscenia_mono_win32_noop_void(void) {}
extern "C" PROSCENIA_MONO_EXPORT uint16_t proscenia_mono_win32_ui_lang(void) { return 0x0409u; }

namespace {
std::string utf16_to_posix_path(const uint16_t* ws) {
    if (!ws) return {};
    std::string out;
    for (size_t i = 0; ws[i] != 0 && i < 4096; ++i) {
        uint32_t cp = ws[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && ws[i + 1] >= 0xDC00u && ws[i + 1] <= 0xDFFFu) {
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (ws[i + 1] - 0xDC00u));
            ++i;
        }
        if (cp == '\\') {
            out.push_back('/');
        } else if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    if (out.rfind("//?/", 0) == 0) out.erase(0, 4);
    return out;
}
} // namespace

extern "C" PROSCENIA_MONO_EXPORT int32_t
proscenia_mono_get_file_attributes_ex_w(const uint16_t* name, uint32_t /*info_level*/,
                                        uint8_t* file_info) {
#if !defined(_WIN32)
    if (!name || !file_info) return 0;
    std::string path = utf16_to_posix_path(name);
    std::memset(file_info, 0, 36u); // sizeof(WIN32_FILE_ATTRIBUTE_DATA)
    struct stat st{};
    int rc = ::stat(path.c_str(), &st);
    if (rc != 0 && errno == ENOENT) {
        char cwd_buf[4096] = {};
        if (::getcwd(cwd_buf, sizeof(cwd_buf)) != nullptr) {
            std::string cwd(cwd_buf);
            while (cwd.size() > 1u && cwd.back() == '/') cwd.pop_back();
            if (cwd.size() > 1u && path.size() > cwd.size() + 1u &&
                path.compare(0, cwd.size(), cwd) == 0 && path[cwd.size()] == '/') {
                rc = ::stat(path.substr(cwd.size()).c_str(), &st);
            }
        }
    }
    if (rc != 0) return 0;
    const uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    std::memcpy(file_info, &attrs, sizeof(attrs));
    const uint64_t fsz = S_ISDIR(st.st_mode) ? 0u : static_cast<uint64_t>(st.st_size);
    const uint32_t fsz_hi = static_cast<uint32_t>(fsz >> 32);
    const uint32_t fsz_lo = static_cast<uint32_t>(fsz & 0xFFFFFFFFu);
    std::memcpy(file_info + 28u, &fsz_hi, sizeof(fsz_hi));
    std::memcpy(file_info + 32u, &fsz_lo, sizeof(fsz_lo));
    auto unix_to_filetime = [](time_t sec) -> uint64_t {
        return (static_cast<uint64_t>(sec) + 11644473600ull) * 10000000ull;
    };
    const uint64_t ft_m = unix_to_filetime(st.st_mtime);
    const uint64_t ft_a = unix_to_filetime(st.st_atime);
    std::memcpy(file_info + 4u, &ft_m, sizeof(ft_m));
    std::memcpy(file_info + 12u, &ft_a, sizeof(ft_a));
    std::memcpy(file_info + 20u, &ft_m, sizeof(ft_m));
    return 1;
#else
    (void)name;
    (void)file_info;
    return 0;
#endif
}

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_delete_file_w(const uint16_t* name) {
#if !defined(_WIN32)
    if (!name) return 0;
    const std::string path = utf16_to_posix_path(name);
    return ::unlink(path.c_str()) == 0 ? 1 : 0;
#else
    (void)name;
    return 0;
#endif
}

extern "C" PROSCENIA_MONO_EXPORT uint32_t proscenia_mono_get_tz_info(void* tz_ptr) {
    if (tz_ptr) std::memset(tz_ptr, 0, 172u);
    return 0u; // TIME_ZONE_ID_UNKNOWN (UTC)
}

extern "C" PROSCENIA_MONO_EXPORT uint32_t proscenia_mono_get_dynamic_tz_info(void* tz_ptr) {
    if (tz_ptr) std::memset(tz_ptr, 0, 432u);
    return 0u;
}

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_decodewebp(const uint8_t* raw,
                                                                   int32_t raw_len, uint8_t* out,
                                                                   int32_t out_len,
                                                                   int32_t stride) {
    auto fn = g_mono_image_decoder.load(std::memory_order_acquire);
    if (!fn || !raw || raw_len <= 0) return 0;
    int32_t w = 0, h = 0;
    if (!fn(raw, static_cast<size_t>(raw_len), out, out_len, stride, &w, &h)) return 0;
    return ((w & 0xFFFF) << 16) | (h & 0xFFFF);
}

extern "C" PROSCENIA_MONO_EXPORT void* proscenia_mono_opdec_load(const uint8_t* data,
                                                                 int32_t len) {
    proscenia_mono_opus_ops_t ops{};
    {
        std::lock_guard<std::mutex> lock(g_mono_opus_mu);
        ops = g_mono_opus_ops;
    }
    return (ops.load && data && len > 0) ? ops.load(data, len) : nullptr;
}

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_opdec_info(void* handle,
                                                                   int32_t* out_samples,
                                                                   int32_t* out_freq,
                                                                   int32_t* out_ch) {
    proscenia_mono_opus_ops_t ops{};
    {
        std::lock_guard<std::mutex> lock(g_mono_opus_mu);
        ops = g_mono_opus_ops;
    }
    return (ops.info && handle) ? ops.info(handle, out_samples, out_freq, out_ch) : 0;
}

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_opdec_read(void* handle, float* pcm,
                                                                   int32_t max_samples) {
    proscenia_mono_opus_ops_t ops{};
    {
        std::lock_guard<std::mutex> lock(g_mono_opus_mu);
        ops = g_mono_opus_ops;
    }
    return (ops.read && handle && pcm && max_samples > 0) ? ops.read(handle, pcm, max_samples) : 0;
}

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_opdec_seek(void* handle, int32_t pos) {
    proscenia_mono_opus_ops_t ops{};
    {
        std::lock_guard<std::mutex> lock(g_mono_opus_mu);
        ops = g_mono_opus_ops;
    }
    return (ops.seek && handle) ? ops.seek(handle, pos) : 0;
}

extern "C" PROSCENIA_MONO_EXPORT void proscenia_mono_opdec_free(void* handle) {
    proscenia_mono_opus_ops_t ops{};
    {
        std::lock_guard<std::mutex> lock(g_mono_opus_mu);
        ops = g_mono_opus_ops;
    }
    if (ops.free_handle && handle) ops.free_handle(handle);
}

namespace {
proscenia_steamworks_provider_t snapshot_steam_provider() {
    std::lock_guard<std::mutex> lock(g_mono_steam_mu);
    return g_mono_steam_provider;
}
} // namespace

extern "C" PROSCENIA_MONO_EXPORT uint8_t proscenia_mono_steam_init(void) {
    const auto p = snapshot_steam_provider();
    return (p.init && p.init(p.ctx) != 0) ? 1u : 0u;
}

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_steam_init_flat(char* /*out_err*/) {
    const auto p = snapshot_steam_provider();
    // ESteamAPIInitResult: 0 = OK, 2 = NoSteamClient.
    return (p.init && p.init(p.ctx) != 0) ? 0 : 2;
}

extern "C" PROSCENIA_MONO_EXPORT int32_t
proscenia_mono_steam_internal_init(const char* /*ver*/, char* /*out_err*/) {
    const auto p = snapshot_steam_provider();
    // ESteamAPIInitResult: 0 = OK, 2 = NoSteamClient.
    return (p.init && p.init(p.ctx) != 0) ? 0 : 2;
}

extern "C" PROSCENIA_MONO_EXPORT uint8_t proscenia_mono_steam_is_running(void) {
    const auto p = snapshot_steam_provider();
    return (p.is_steam_running && p.is_steam_running(p.ctx) != 0) ? 1u : 0u;
}

extern "C" PROSCENIA_MONO_EXPORT uint8_t proscenia_mono_steam_restart(uint32_t app_id) {
    const auto p = snapshot_steam_provider();
    return (p.restart_app_if_necessary && p.restart_app_if_necessary(p.ctx, app_id) != 0) ? 1u : 0u;
}

extern "C" PROSCENIA_MONO_EXPORT void proscenia_mono_steam_shutdown(void) {
    const auto p = snapshot_steam_provider();
    if (p.shutdown) p.shutdown(p.ctx);
}

extern "C" PROSCENIA_MONO_EXPORT void proscenia_mono_steam_run_callbacks(void) {
    const auto p = snapshot_steam_provider();
    if (p.run_callbacks) p.run_callbacks(p.ctx);
}

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_steam_get_pipe(void) {
    const auto p = snapshot_steam_provider();
    return p.get_h_steam_pipe ? p.get_h_steam_pipe(p.ctx) : 0;
}

extern "C" PROSCENIA_MONO_EXPORT int32_t proscenia_mono_steam_get_user(void) {
    const auto p = snapshot_steam_provider();
    return p.get_h_steam_user ? p.get_h_steam_user(p.ctx) : 0;
}

extern "C" PROSCENIA_MONO_EXPORT void* proscenia_mono_steam_create_interface(const char* ver) {
    const auto p = snapshot_steam_provider();
    return (p.create_interface && ver) ? p.create_interface(p.ctx, ver) : nullptr;
}

extern "C" PROSCENIA_MONO_EXPORT void* proscenia_mono_steam_client_get_utils(void* self,
                                                                             int32_t pipe,
                                                                             const char* ver) {
    const auto p = snapshot_steam_provider();
    return (p.get_client_utils && self && ver) ? p.get_client_utils(p.ctx, self, pipe, ver)
                                               : nullptr;
}

extern "C" PROSCENIA_MONO_EXPORT uint8_t proscenia_mono_steam_req_current_stats(void* self) {
    const auto p = snapshot_steam_provider();
    return (p.request_current_stats && self && p.request_current_stats(p.ctx, self) != 0) ? 1u
                                                                                           : 0u;
}

extern "C" PROSCENIA_MONO_EXPORT void proscenia_mono_steam_noop_void(void) {}

#define PROSCENIA_MONO_STEAM_CLIENT_GET4(Name)                                                     \
    extern "C" PROSCENIA_MONO_EXPORT void* proscenia_mono_steam_client_##Name(                     \
        void* self, int32_t h_user, int32_t h_pipe, const char* ver) {                             \
        const auto p = snapshot_steam_provider();                                                  \
        return (p.get_client_interface && self && ver)                                             \
                   ? p.get_client_interface(p.ctx, #Name, self, h_user, h_pipe, ver)               \
                   : nullptr;                                                                      \
    }

PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamUser)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamFriends)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamMatchmaking)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamMatchmakingServers)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamGenericInterface)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamUserStats)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamApps)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamNetworking)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamRemoteStorage)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamScreenshots)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamGameSearch)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamHTTP)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamController)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamUGC)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamAppList)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamMusic)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamMusicRemote)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamHTMLSurface)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamInventory)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamVideo)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamParentalSettings)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamInput)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamParties)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamRemotePlay)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamGameServer)
PROSCENIA_MONO_STEAM_CLIENT_GET4(GetISteamGameServerStats)
#undef PROSCENIA_MONO_STEAM_CLIENT_GET4

// Keep __Internal P/Invoke symbols alive even under aggressive static-archive dead-stripping.
extern "C" const void* const proscenia_mono_pinvoke_keepalive[] = {
    reinterpret_cast<const void*>(&proscenia_mono_win32_zero),
    reinterpret_cast<const void*>(&proscenia_mono_win32_one),
    reinterpret_cast<const void*>(&proscenia_mono_win32_noop_void),
    reinterpret_cast<const void*>(&proscenia_mono_win32_ui_lang),
    reinterpret_cast<const void*>(&proscenia_mono_get_file_attributes_ex_w),
    reinterpret_cast<const void*>(&proscenia_mono_delete_file_w),
    reinterpret_cast<const void*>(&proscenia_mono_get_tz_info),
    reinterpret_cast<const void*>(&proscenia_mono_get_dynamic_tz_info),
    reinterpret_cast<const void*>(&proscenia_mono_decodewebp),
    reinterpret_cast<const void*>(&proscenia_mono_opdec_load),
    reinterpret_cast<const void*>(&proscenia_mono_opdec_info),
    reinterpret_cast<const void*>(&proscenia_mono_opdec_read),
    reinterpret_cast<const void*>(&proscenia_mono_opdec_seek),
    reinterpret_cast<const void*>(&proscenia_mono_opdec_free),
    reinterpret_cast<const void*>(&proscenia_mono_steam_init),
    reinterpret_cast<const void*>(&proscenia_mono_steam_init_flat),
    reinterpret_cast<const void*>(&proscenia_mono_steam_internal_init),
    reinterpret_cast<const void*>(&proscenia_mono_steam_is_running),
    reinterpret_cast<const void*>(&proscenia_mono_steam_restart),
    reinterpret_cast<const void*>(&proscenia_mono_steam_shutdown),
    reinterpret_cast<const void*>(&proscenia_mono_steam_run_callbacks),
    reinterpret_cast<const void*>(&proscenia_mono_steam_get_pipe),
    reinterpret_cast<const void*>(&proscenia_mono_steam_get_user),
    reinterpret_cast<const void*>(&proscenia_mono_steam_create_interface),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_get_utils),
    reinterpret_cast<const void*>(&proscenia_mono_steam_req_current_stats),
    reinterpret_cast<const void*>(&proscenia_mono_steam_noop_void),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamUser),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamFriends),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamMatchmaking),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamMatchmakingServers),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamGenericInterface),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamUserStats),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamApps),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamNetworking),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamRemoteStorage),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamScreenshots),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamGameSearch),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamHTTP),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamController),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamUGC),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamAppList),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamMusic),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamMusicRemote),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamHTMLSurface),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamInventory),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamVideo),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamParentalSettings),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamInput),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamParties),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamRemotePlay),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamGameServer),
    reinterpret_cast<const void*>(&proscenia_mono_steam_client_GetISteamGameServerStats),
};
