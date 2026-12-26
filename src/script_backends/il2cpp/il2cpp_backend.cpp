#include "il2cpp_backend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace {

namespace fs = std::filesystem;

// Opaque C handles mirroring the public IL2CPP C API (resolved dynamically via dlsym).
struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct Il2CppObject;
struct Il2CppString;
struct Il2CppArray;
struct Il2CppType;
struct Il2CppReflectionType;
struct Il2CppException;
struct Il2CppThread;
struct Il2CppCustomAttrInfo;
struct MethodInfo;
struct FieldInfo;
using Il2CppMethodPointer = void (*)();
using Il2CppChar = uint16_t;
#if defined(_WIN32)
using Il2CppNativeChar = uint16_t;
#else
using Il2CppNativeChar = char;
#endif

// Standard ECMA-335 / IL2CPP element type enum values (public CLI specification).
enum Il2CppElemType : int32_t {
    kElemEnd = 0x00,
    kElemVoid = 0x01,
    kElemBoolean = 0x02,
    kElemChar = 0x03,
    kElemI1 = 0x04,
    kElemU1 = 0x05,
    kElemI2 = 0x06,
    kElemU2 = 0x07,
    kElemI4 = 0x08,
    kElemU4 = 0x09,
    kElemI8 = 0x0a,
    kElemU8 = 0x0b,
    kElemR4 = 0x0c,
    kElemR8 = 0x0d,
    kElemString = 0x0e,
    kElemPtr = 0x0f,
    kElemByRef = 0x10,
    kElemValueType = 0x11,
    kElemClass = 0x12,
    kElemVar = 0x13,
    kElemArray = 0x14,
    kElemGenericInst = 0x15,
    kElemI = 0x18,
    kElemU = 0x19,
    kElemObject = 0x1c,
    kElemSzArray = 0x1d,
};

struct Il2CppApi {
    void* dl = nullptr;

    int (*init)(const char* domain_name) = nullptr;
    void (*shutdown)() = nullptr;
    void (*set_data_dir)(const char* data_path) = nullptr;
    void (*set_config_dir)(const char* config_path) = nullptr;
    void (*set_temp_dir)(const char* temp_path) = nullptr;
    void (*set_commandline_arguments)(int argc, const char* const argv[], const char* basedir) = nullptr;
    void (*register_log_callback)(void (*cb)(const char*)) = nullptr;
    void (*set_find_plugin_callback)(const Il2CppNativeChar* (*cb)(const Il2CppNativeChar*)) = nullptr;

    void (*add_internal_call)(const char* name, Il2CppMethodPointer method) = nullptr;
    Il2CppMethodPointer (*resolve_icall)(const char* name) = nullptr;

    Il2CppDomain* (*domain_get)() = nullptr;
    const Il2CppAssembly** (*domain_get_assemblies)(const Il2CppDomain* domain, size_t* size) = nullptr;
    const Il2CppImage* (*assembly_get_image)(const Il2CppAssembly* assembly) = nullptr;
    const Il2CppImage* (*get_corlib)() = nullptr;
    const char* (*image_get_name)(const Il2CppImage* image) = nullptr;

    Il2CppClass* (*class_from_name)(const Il2CppImage* image, const char* namespaze,
                                    const char* name) = nullptr;
    Il2CppClass* (*class_from_il2cpp_type)(const Il2CppType* type) = nullptr;
    Il2CppClass* (*class_from_system_type)(Il2CppReflectionType* type) = nullptr;
    Il2CppClass* (*class_get_nested_types)(Il2CppClass* klass, void** iter) = nullptr;
    const MethodInfo* (*class_get_methods)(Il2CppClass* klass, void** iter) = nullptr;
    const MethodInfo* (*class_get_method_from_name)(Il2CppClass* klass, const char* name,
                                                    int args_count) = nullptr;
    FieldInfo* (*class_get_fields)(Il2CppClass* klass, void** iter) = nullptr;
    FieldInfo* (*class_get_field_from_name)(Il2CppClass* klass, const char* name) = nullptr;
    Il2CppClass* (*class_get_parent)(Il2CppClass* klass) = nullptr;
    const char* (*class_get_name)(Il2CppClass* klass) = nullptr;
    const char* (*class_get_namespace)(Il2CppClass* klass) = nullptr;
    bool (*class_is_valuetype)(const Il2CppClass* klass) = nullptr;
    bool (*class_is_enum)(const Il2CppClass* klass) = nullptr;
    bool (*class_is_interface)(const Il2CppClass* klass) = nullptr;
    int (*class_get_flags)(const Il2CppClass* klass) = nullptr;
    bool (*class_is_assignable_from)(Il2CppClass* klass, Il2CppClass* oklass) = nullptr;
    const Il2CppType* (*class_enum_basetype)(Il2CppClass* klass) = nullptr;
    Il2CppClass* (*class_get_element_class)(Il2CppClass* klass) = nullptr;
    int32_t (*class_instance_size)(Il2CppClass* klass) = nullptr;
    int32_t (*class_value_size)(Il2CppClass* klass, uint32_t* align) = nullptr;
    const Il2CppType* (*class_get_type)(Il2CppClass* klass) = nullptr;
    void (*runtime_class_init)(Il2CppClass* klass) = nullptr;

    const char* (*method_get_name)(const MethodInfo* method) = nullptr;
    uint32_t (*method_get_param_count)(const MethodInfo* method) = nullptr;
    const Il2CppType* (*method_get_param)(const MethodInfo* method, uint32_t index) = nullptr;
    const Il2CppType* (*method_get_return_type)(const MethodInfo* method) = nullptr;
    bool (*method_is_instance)(const MethodInfo* method) = nullptr;
    uint32_t (*method_get_flags)(const MethodInfo* method, uint32_t* iflags) = nullptr;
    Il2CppClass* (*method_get_class)(const MethodInfo* method) = nullptr;

    const char* (*field_get_name)(FieldInfo* field) = nullptr;
    int (*field_get_flags)(FieldInfo* field) = nullptr;
    size_t (*field_get_offset)(FieldInfo* field) = nullptr;
    const Il2CppType* (*field_get_type)(FieldInfo* field) = nullptr;
    void (*field_get_value)(Il2CppObject* obj, FieldInfo* field, void* value) = nullptr;
    void (*field_set_value)(Il2CppObject* obj, FieldInfo* field, void* value) = nullptr;
    void (*field_set_value_object)(Il2CppObject* obj, FieldInfo* field, Il2CppObject* value) = nullptr;
    bool (*field_has_attribute)(FieldInfo* field, Il2CppClass* attr_class) = nullptr;

    int (*type_get_type)(const Il2CppType* type) = nullptr;
    bool (*type_is_byref)(const Il2CppType* type) = nullptr;
    Il2CppClass* (*type_get_class_or_element_class)(const Il2CppType* type) = nullptr;
    char* (*type_get_name)(const Il2CppType* type) = nullptr;
    Il2CppObject* (*type_get_object)(const Il2CppType* type) = nullptr;

    Il2CppObject* (*object_new)(const Il2CppClass* klass) = nullptr;
    Il2CppClass* (*object_get_class)(Il2CppObject* obj) = nullptr;
    void* (*object_unbox)(Il2CppObject* obj) = nullptr;
    Il2CppObject* (*value_box)(Il2CppClass* klass, void* data) = nullptr;
    uint32_t (*object_header_size)() = nullptr;
    uint32_t (*array_object_header_size)() = nullptr;

    Il2CppObject* (*runtime_invoke)(const MethodInfo* method, void* obj, void** params,
                                    Il2CppException** exc) = nullptr;
    void (*runtime_object_init_exception)(Il2CppObject* obj, Il2CppException** exc) = nullptr;

    Il2CppString* (*string_new_len)(const char* str, uint32_t length) = nullptr;
    Il2CppChar* (*string_chars)(Il2CppString* str) = nullptr;
    int32_t (*string_length)(Il2CppString* str) = nullptr;

    Il2CppArray* (*array_new)(Il2CppClass* elementTypeInfo, uintptr_t length) = nullptr;
    uint32_t (*array_length)(Il2CppArray* array) = nullptr;
    int (*array_element_size)(const Il2CppClass* array_class) = nullptr;

    uintptr_t (*gchandle_new)(Il2CppObject* obj, bool pinned) = nullptr;
    uintptr_t (*gchandle_new_weakref)(Il2CppObject* obj, bool track_resurrection) = nullptr;
    Il2CppObject* (*gchandle_get_target)(uintptr_t gchandle) = nullptr;
    void (*gchandle_free)(uintptr_t gchandle) = nullptr;
    void (*gc_collect)(int maxGenerations) = nullptr;
    void (*gc_wbarrier_set_field)(Il2CppObject* obj, void** targetAddress, void* object) = nullptr;
    int64_t (*gc_get_used_size)() = nullptr;

    void (*format_exception)(const Il2CppException* ex, char* message, int message_size) = nullptr;
    void (*format_stack_trace)(const Il2CppException* ex, char* output, int output_size) = nullptr;
    void (*raise_exception)(Il2CppException* ex) = nullptr;
    Il2CppException* (*exception_from_name_msg)(const Il2CppImage* image, const char* name_space,
                                                const char* name, const char* msg) = nullptr;

    Il2CppThread* (*thread_attach)(Il2CppDomain* domain) = nullptr;
    void (*thread_detach)(Il2CppThread* thread) = nullptr;
    Il2CppThread* (*thread_current)() = nullptr;
    void (*free_mem)(void* ptr) = nullptr;
};

template <typename Fn>
bool load_sym(void* dl, const char* name, Fn& out) {
#if !defined(_WIN32)
    void* p = dlsym(dl, name);
    out = reinterpret_cast<Fn>(p);
    return p != nullptr;
#else
    (void)dl;
    (void)name;
    out = nullptr;
    return false;
#endif
}

void set_err(proscenia_error_buf_t* out_err, std::string_view msg) noexcept {
    if (!out_err || !out_err->data || out_err->capacity == 0u) return;
    const size_t n = std::min(msg.size(), out_err->capacity - 1u);
    std::memcpy(out_err->data, msg.data(), n);
    out_err->data[n] = '\0';
}

void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string utf16_to_utf8(const Il2CppChar* chars, int32_t len) {
    if (!chars || len <= 0) return {};
    std::string out;
    out.reserve(static_cast<size_t>(len));
    for (int32_t i = 0; i < len; ++i) {
        const uint32_t u = chars[i];
        if (u >= 0xD800u && u <= 0xDBFFu && i + 1 < len) {
            const uint32_t lo = chars[i + 1];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                const uint32_t cp = 0x10000u + (((u - 0xD800u) << 10u) | (lo - 0xDC00u));
                append_utf8_cp(out, cp);
                ++i;
                continue;
            }
        }
        append_utf8_cp(out, u);
    }
    return out;
}

#if defined(_WIN32)
std::u16string utf8_to_utf16(std::string_view utf8) {
    std::u16string out;
    out.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        const uint8_t b0 = static_cast<uint8_t>(utf8[i]);
        uint32_t cp = 0;
        size_t step = 1u;
        if ((b0 & 0x80u) == 0u) {
            cp = b0;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < utf8.size()) {
            cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6u) |
                 static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu);
            step = 2u;
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < utf8.size()) {
            cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12u) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu) << 6u) |
                 static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 2u]) & 0x3Fu);
            step = 3u;
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < utf8.size()) {
            cp = (static_cast<uint32_t>(b0 & 0x07u) << 18u) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 1u]) & 0x3Fu) << 12u) |
                 (static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 2u]) & 0x3Fu) << 6u) |
                 static_cast<uint32_t>(static_cast<uint8_t>(utf8[i + 3u]) & 0x3Fu);
            step = 4u;
        }
        i += step;
        if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char16_t>(cp));
        } else {
            const uint32_t v = cp - 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u | (v >> 10u)));
            out.push_back(static_cast<char16_t>(0xDC00u | (v & 0x3FFu)));
        }
    }
    return out;
}
#endif

// ABI marshaling descriptor for each parameter of an IL2CPP internal call.
enum class ParamAbiKind : uint8_t {
    GpObject,
    GpPtr,
    GpBool,
    GpI32,
    GpU32,
    GpI64,
    GpU64,
    GpString,
    GpStructSmall1, // <= 8-byte non-HFA struct passed in 1 GP reg -> passed to icall as PROSCENIA_VAL_PTR
    GpStructSmall2, // 9..16-byte non-HFA struct passed in 2 GP regs -> passed to icall as PROSCENIA_VAL_PTR
    GpStructIndirect, // > 16-byte struct passed by hidden pointer in 1 GP reg
    FpF32,
    FpF64,
    FpVec2,
    FpVec3,
    FpVec4,
    FpQuat,
};

enum class RetAbiKind : uint8_t {
    Gp,   // void, bool, int, ptr, object, string
    F32,
    F64,
    Vec2,
    Vec3,
    Vec4,
};

struct ParamPlan {
    ParamAbiKind kind = ParamAbiKind::GpObject;
    uint16_t struct_size = 0u;
};

struct Il2CppImpl;

struct IcallSlotData {
    proscenia_script_host_t* host = nullptr;
    Il2CppImpl* impl = nullptr;
    proscenia_icall_fn fn = nullptr;
    void* user_data = nullptr;
    std::string signature;
    std::vector<ParamPlan> params;
    RetAbiKind ret_kind = RetAbiKind::Gp;
};

struct RegisteredIcallEntry {
    proscenia_icall_fn fn = nullptr;
    void* user_data = nullptr;
};

struct Il2CppImpl {
    Il2CppApi api{};
    bool initialized = false;
    bool owns_il2cpp_lifetime = false;
    Il2CppDomain* domain = nullptr;
    std::string game_data_dir;
    std::string plugins_dir;
    void (*log_fn)(int32_t level, const char* utf8_msg, void* user_data) = nullptr;
    void* log_user_data = nullptr;

    proscenia_script_stats_t stats{};
    std::unordered_map<std::string, const Il2CppImage*> images_by_name;
    std::vector<const Il2CppImage*> all_images;

    std::unordered_map<std::string, RegisteredIcallEntry> icalls;
    std::vector<FieldInfo*> field_defs;
    std::unordered_map<FieldInfo*, uint32_t> field_id_by_ptr;
    struct MethodCacheKey {
        uintptr_t klass = 0;
        std::string name;
        uint32_t param_count = 0;
        bool operator==(const MethodCacheKey& o) const noexcept {
            return klass == o.klass && param_count == o.param_count && name == o.name;
        }
    };
    struct MethodCacheHash {
        size_t operator()(const MethodCacheKey& k) const noexcept {
            size_t h = std::hash<uintptr_t>{}(k.klass);
            h ^= std::hash<std::string>{}(k.name) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= std::hash<uint32_t>{}(k.param_count) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    std::unordered_map<MethodCacheKey, const MethodInfo*, MethodCacheHash> method_cache;

    Il2CppClass* cls_object = nullptr;
    Il2CppClass* cls_string = nullptr;
    Il2CppClass* cls_byte = nullptr;
    Il2CppClass* cls_sbyte = nullptr;
    Il2CppClass* cls_int16 = nullptr;
    Il2CppClass* cls_uint16 = nullptr;
    Il2CppClass* cls_char = nullptr;
    Il2CppClass* cls_int32 = nullptr;
    Il2CppClass* cls_uint32 = nullptr;
    Il2CppClass* cls_int64 = nullptr;
    Il2CppClass* cls_uint64 = nullptr;
    Il2CppClass* cls_single = nullptr;
    Il2CppClass* cls_double = nullptr;
    Il2CppClass* cls_boolean = nullptr;
    Il2CppClass* cls_unity_object = nullptr;
    Il2CppClass* cls_serialize_field = nullptr;
    Il2CppClass* cls_serialize_ref = nullptr;

    std::mutex mu;
};

// Global single-process IL2CPP trampoline pools (100% AOT compiled, zero JIT).
constexpr size_t kMaxGpSlots = 2048u;
constexpr size_t kMaxF32Slots = 128u;
constexpr size_t kMaxF64Slots = 64u;
constexpr size_t kMaxVec2Slots = 64u;
constexpr size_t kMaxVec3Slots = 64u;
constexpr size_t kMaxVec4Slots = 64u;

std::mutex g_trampoline_mu;
std::array<IcallSlotData, kMaxGpSlots> g_gp_slots;
std::array<IcallSlotData, kMaxF32Slots> g_f32_slots;
std::array<IcallSlotData, kMaxF64Slots> g_f64_slots;
std::array<IcallSlotData, kMaxVec2Slots> g_vec2_slots;
std::array<IcallSlotData, kMaxVec3Slots> g_vec3_slots;
std::array<IcallSlotData, kMaxVec4Slots> g_vec4_slots;
size_t g_gp_used = 0;
size_t g_f32_used = 0;
size_t g_f64_used = 0;
size_t g_vec2_used = 0;
size_t g_vec3_used = 0;
size_t g_vec4_used = 0;

Il2CppImpl* g_active_il2cpp_impl = nullptr;
std::mutex g_plugin_cache_mu;
std::unordered_map<std::string, std::string> g_plugin_path_cache;

void il2cpp_log_bridge(const char* msg) {
    if (!msg) return;
    if (auto* impl = g_active_il2cpp_impl; impl && impl->log_fn) {
        impl->log_fn(1, msg, impl->log_user_data);
    } else {
        std::fprintf(stderr, "[IL2CPP] %s\n", msg);
    }
}

const Il2CppNativeChar* il2cpp_find_plugin_bridge(const Il2CppNativeChar* name_in) {
    if (!name_in) return nullptr;
#if defined(_WIN32)
    return name_in;
#else
    const std::string name(name_in);
    if (name.empty()) return name_in;

    std::lock_guard<std::mutex> lock(g_plugin_cache_mu);
    if (auto it = g_plugin_path_cache.find(name); it != g_plugin_path_cache.end()) {
        return it->second.c_str();
    }
    auto* impl = g_active_il2cpp_impl;
    if (!impl || impl->plugins_dir.empty()) return name_in;

    const fs::path pdir(impl->plugins_dir);
    std::error_code ec;
    const std::vector<fs::path> candidates = {
        pdir / (name + ".bundle") / "Contents" / "MacOS" / ("lib" + name + ".dylib"),
        pdir / (name + ".bundle") / "Contents" / "MacOS" / name,
        pdir / (name + ".bundle"),
        pdir / ("lib" + name + ".dylib"),
        pdir / (name + ".dylib"),
        pdir / ("lib" + name + ".bundle") / "Contents" / "MacOS" / ("lib" + name + ".dylib"),
        pdir / ("lib" + name + ".bundle"),
    };
    for (const auto& c : candidates) {
        if (fs::is_regular_file(c, ec)) {
            auto [it, _] = g_plugin_path_cache.emplace(name, c.string());
            return it->second.c_str();
        }
    }
    return name_in;
#endif
}

float low_f32_from_f64(double d) noexcept {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    const uint32_t lo = static_cast<uint32_t>(bits & 0xFFFFFFFFu);
    float out = 0.0f;
    std::memcpy(&out, &lo, sizeof(out));
    return out;
}

proscenia_value_t dispatch_icall_slot(const IcallSlotData& slot, const uintptr_t* gp,
                                      const double* fp, const uint8_t* stk_bytes,
                                      size_t stk_size) {
    proscenia_value_t result{};
    result.kind = PROSCENIA_VAL_VOID;
    if (!slot.fn || !slot.host || !slot.impl) return result;

    ++slot.impl->stats.icall_invokes;
    static const int trace_icalls = []() {
        const char* e = std::getenv("PROSCENIA_TRACE_ICALLS");
        if (!e || !e[0] || e[0] == '0') return 0;
        return std::atoi(e);
    }();
    if (trace_icalls == 1) {
        std::fprintf(stderr, "[IL2CPP-ICALL#%llu] %s\n",
                     static_cast<unsigned long long>(slot.impl->stats.icall_invokes),
                     slot.signature.c_str());
    }
    static const char* trace_stack_filter = std::getenv("PROSCENIA_TRACE_STACK");
    if (trace_stack_filter && trace_stack_filter[0] &&
        slot.signature.find(trace_stack_filter) != std::string::npos &&
        slot.impl->api.get_corlib && slot.impl->api.class_from_name &&
        slot.impl->api.class_get_method_from_name && slot.impl->api.runtime_invoke &&
        slot.impl->api.string_chars && slot.impl->api.string_length) {
        static thread_local bool in_st = false;
        if (!in_st) {
            in_st = true;
            Il2CppClass* env_cls =
                slot.impl->api.class_from_name(slot.impl->api.get_corlib(), "System", "Environment");
            const MethodInfo* m_st =
                env_cls ? slot.impl->api.class_get_method_from_name(env_cls, "get_StackTrace", 0)
                        : nullptr;
            if (m_st) {
                Il2CppException* ex = nullptr;
                Il2CppObject* st_obj = slot.impl->api.runtime_invoke(m_st, nullptr, nullptr, &ex);
                if (!ex && st_obj) {
                    auto* s = reinterpret_cast<Il2CppString*>(st_obj);
                    const std::string utf8 = utf16_to_utf8(slot.impl->api.string_chars(s),
                                                           slot.impl->api.string_length(s));
                    std::fprintf(stderr, "[IL2CPP-STACK#%llu] %s\n%s\n",
                                 static_cast<unsigned long long>(slot.impl->stats.icall_invokes),
                                 slot.signature.c_str(), utf8.c_str());
                }
            }
            in_st = false;
        }
    }

    const size_t n = slot.params.size();
    std::vector<proscenia_value_t> argv(n);
    std::vector<std::string> temp_strings;
    std::vector<std::vector<uint8_t>> temp_structs;
    temp_strings.reserve(4u);
    temp_structs.reserve(4u);

    size_t gi = 0;
    size_t fi = 0;
    size_t stk_off = 0;
#if defined(__APPLE__) && defined(__aarch64__)
    constexpr bool kDarwinArm64Stack = true;
#else
    constexpr bool kDarwinArm64Stack = false;
#endif
    auto read_stk = [&](void* out, size_t sz, size_t align) {
        if (!stk_bytes || sz == 0u) {
            if (out && sz > 0u) std::memset(out, 0, sz);
            return;
        }
        const size_t a = kDarwinArm64Stack ? std::max<size_t>(1u, align) : 8u;
        const size_t step = kDarwinArm64Stack ? sz : ((sz + 7u) & ~size_t(7u));
        stk_off = (stk_off + a - 1u) & ~(a - 1u);
        if (stk_off + sz <= stk_size) {
            std::memcpy(out, stk_bytes + stk_off, sz);
        } else {
            std::memset(out, 0, sz);
        }
        stk_off += step;
    };
    auto next_gp_uptr = [&]() -> uintptr_t {
        if (gi < 8u) return gp[gi++];
        uintptr_t v = 0u;
        read_stk(&v, sizeof(v), alignof(uintptr_t));
        return v;
    };
    auto next_gp_u32 = [&]() -> uint32_t {
        if (gi < 8u) return static_cast<uint32_t>(gp[gi++]);
        uint32_t v = 0u;
        read_stk(&v, sizeof(v), alignof(uint32_t));
        return v;
    };
    auto next_gp_u8 = [&]() -> uint8_t {
        if (gi < 8u) return static_cast<uint8_t>(gp[gi++] & 0xFFu);
        uint8_t v = 0u;
        read_stk(&v, sizeof(v), alignof(uint8_t));
        return v;
    };
    auto next_fp_f32 = [&]() -> float {
        if (fi < 8u) return low_f32_from_f64(fp[fi++]);
        float v = 0.0f;
        read_stk(&v, sizeof(v), alignof(float));
        return v;
    };
    auto next_fp_f64 = [&]() -> double {
        if (fi < 8u) return fp[fi++];
        double v = 0.0;
        read_stk(&v, sizeof(v), alignof(double));
        return v;
    };
    for (size_t i = 0; i < n; ++i) {
        const auto& pp = slot.params[i];
        auto& dst = argv[i];
        switch (pp.kind) {
            case ParamAbiKind::GpObject: {
                const uintptr_t v = next_gp_uptr();
                dst.kind = PROSCENIA_VAL_OBJECT;
                dst.as.obj = static_cast<proscenia_vm_object_t>(v);
                break;
            }
            case ParamAbiKind::GpPtr: {
                const uintptr_t v = next_gp_uptr();
                dst.kind = PROSCENIA_VAL_PTR;
                dst.as.ptr = reinterpret_cast<void*>(v);
                break;
            }
            case ParamAbiKind::GpBool: {
                const uint8_t v = next_gp_u8();
                dst.kind = PROSCENIA_VAL_BOOL;
                dst.as.b = v ? 1 : 0;
                break;
            }
            case ParamAbiKind::GpI32: {
                const uint32_t v = next_gp_u32();
                dst.kind = PROSCENIA_VAL_I32;
                dst.as.i32 = static_cast<int32_t>(v);
                break;
            }
            case ParamAbiKind::GpU32: {
                const uint32_t v = next_gp_u32();
                dst.kind = PROSCENIA_VAL_U32;
                dst.as.u32 = v;
                break;
            }
            case ParamAbiKind::GpI64: {
                const uintptr_t v = next_gp_uptr();
                dst.kind = PROSCENIA_VAL_I64;
                dst.as.i64 = static_cast<int64_t>(v);
                break;
            }
            case ParamAbiKind::GpU64: {
                const uintptr_t v = next_gp_uptr();
                dst.kind = PROSCENIA_VAL_U64;
                dst.as.u64 = static_cast<uint64_t>(v);
                break;
            }
            case ParamAbiKind::GpString: {
                const uintptr_t v = next_gp_uptr();
                dst.kind = PROSCENIA_VAL_UTF8_VIEW;
                auto* s = reinterpret_cast<Il2CppString*>(v);
                if (s && slot.impl->api.string_chars && slot.impl->api.string_length) {
                    const int32_t slen = slot.impl->api.string_length(s);
                    const Il2CppChar* schars = slot.impl->api.string_chars(s);
                    temp_strings.push_back(utf16_to_utf8(schars, slen));
                    dst.as.utf8 = {temp_strings.back().data(), temp_strings.back().size()};
                } else {
                    dst.as.utf8 = {nullptr, 0u};
                }
                break;
            }
            case ParamAbiKind::GpStructSmall1: {
                const size_t sz = std::max<size_t>(1u, std::min<size_t>(pp.struct_size, 8u));
                temp_structs.emplace_back(sz, 0u);
                if (gi < 8u) {
                    const uintptr_t v0 = gp[gi++];
                    std::memcpy(temp_structs.back().data(), &v0, sz);
                } else {
                    read_stk(temp_structs.back().data(), sz, std::min<size_t>(sz, 8u));
                }
                dst.kind = PROSCENIA_VAL_PTR;
                dst.as.ptr = temp_structs.back().data();
                break;
            }
            case ParamAbiKind::GpStructSmall2: {
                const size_t sz = std::max<size_t>(1u, std::min<size_t>(pp.struct_size, 16u));
                temp_structs.emplace_back(sz, 0u);
                if (gi + 1u < 8u) {
                    uintptr_t pair[2] = {gp[gi], gp[gi + 1u]};
                    gi += 2u;
                    std::memcpy(temp_structs.back().data(), pair, sz);
                } else {
                    gi = 8u;
                    read_stk(temp_structs.back().data(), sz, 8u);
                }
                dst.kind = PROSCENIA_VAL_PTR;
                dst.as.ptr = temp_structs.back().data();
                break;
            }
            case ParamAbiKind::GpStructIndirect: {
                const uintptr_t p = next_gp_uptr();
                dst.kind = PROSCENIA_VAL_PTR;
                dst.as.ptr = reinterpret_cast<void*>(p);
                break;
            }
            case ParamAbiKind::FpF32: {
                const float v = next_fp_f32();
                dst.kind = PROSCENIA_VAL_F32;
                dst.as.f32 = v;
                break;
            }
            case ParamAbiKind::FpF64: {
                const double v = next_fp_f64();
                dst.kind = PROSCENIA_VAL_F64;
                dst.as.f64 = v;
                break;
            }
            case ParamAbiKind::FpVec2: {
                float vals[2]{0.0f, 0.0f};
                if (fi + 1u < 8u) {
                    vals[0] = low_f32_from_f64(fp[fi++]);
                    vals[1] = low_f32_from_f64(fp[fi++]);
                } else {
                    fi = 8u;
                    read_stk(vals, sizeof(vals), alignof(float));
                }
                dst.kind = PROSCENIA_VAL_VEC2;
                dst.as.v2 = {vals[0], vals[1]};
                break;
            }
            case ParamAbiKind::FpVec3: {
                float vals[3]{0.0f, 0.0f, 0.0f};
                if (fi + 2u < 8u) {
                    vals[0] = low_f32_from_f64(fp[fi++]);
                    vals[1] = low_f32_from_f64(fp[fi++]);
                    vals[2] = low_f32_from_f64(fp[fi++]);
                } else {
                    fi = 8u;
                    read_stk(vals, sizeof(vals), alignof(float));
                }
                dst.kind = PROSCENIA_VAL_VEC3;
                dst.as.v3 = {vals[0], vals[1], vals[2]};
                break;
            }
            case ParamAbiKind::FpVec4:
            case ParamAbiKind::FpQuat: {
                float vals[4]{0.0f, 0.0f, 0.0f, 0.0f};
                if (fi + 3u < 8u) {
                    vals[0] = low_f32_from_f64(fp[fi++]);
                    vals[1] = low_f32_from_f64(fp[fi++]);
                    vals[2] = low_f32_from_f64(fp[fi++]);
                    vals[3] = low_f32_from_f64(fp[fi++]);
                } else {
                    fi = 8u;
                    read_stk(vals, sizeof(vals), alignof(float));
                }
                dst.kind = (pp.kind == ParamAbiKind::FpQuat) ? PROSCENIA_VAL_QUAT : PROSCENIA_VAL_VEC4;
                dst.as.v4 = {vals[0], vals[1], vals[2], vals[3]};
                break;
            }
        }
    }

    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    const proscenia_script_status_t st =
        slot.fn(slot.user_data, slot.host, static_cast<uint32_t>(n), argv.data(), &result, &err);
    if (trace_icalls >= 2) {
        const std::string& sig = slot.signature;
        const bool interesting =
            sig.find("FindObjects") != std::string::npos ||
            sig.find("AddComponent") != std::string::npos ||
            sig.find("LoadAsset") != std::string::npos ||
            sig.find("SetColor") != std::string::npos ||
            sig.find("SetFloat") != std::string::npos ||
            sig.find("SetTexture") != std::string::npos ||
            sig.find("AudioSource") != std::string::npos ||
            sig.find("VideoPlayer") != std::string::npos ||
            sig.find("LoadScene") != std::string::npos ||
            sig.find("Resources") != std::string::npos ||
            sig.find("AsyncOperation") != std::string::npos ||
            sig.find("WebRequest") != std::string::npos;
        if (interesting) {
            std::fprintf(stderr, "[IL2CPP-ICALL#%llu] %s(",
                         static_cast<unsigned long long>(slot.impl->stats.icall_invokes),
                         sig.c_str());
            for (size_t i = 0; i < n; ++i) {
                if (i) std::fprintf(stderr, ", ");
                const auto& a = argv[i];
                if (a.kind == PROSCENIA_VAL_I32) {
                    std::fprintf(stderr, "i32=%d", a.as.i32);
                } else if (a.kind == PROSCENIA_VAL_F32) {
                    std::fprintf(stderr, "f32=%.3f", a.as.f32);
                } else if (a.kind == PROSCENIA_VAL_BOOL) {
                    std::fprintf(stderr, "b=%d", a.as.b);
                } else if (a.kind == PROSCENIA_VAL_UTF8_VIEW) {
                    std::fprintf(stderr, "str=\"%.*s\"",
                                 static_cast<int>(std::min<size_t>(a.as.utf8.length, 96u)),
                                 a.as.utf8.data ? a.as.utf8.data : "");
                } else if (a.kind == PROSCENIA_VAL_OBJECT && a.as.obj) {
                    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(a.as.obj));
                    Il2CppClass* oc = slot.impl->api.object_get_class
                                          ? slot.impl->api.object_get_class(o)
                                          : nullptr;
                    const char* onm =
                        (oc && slot.impl->api.class_get_name) ? slot.impl->api.class_get_name(oc)
                                                              : "?";
                    if (onm && std::strcmp(onm, "RuntimeType") == 0 &&
                        slot.impl->api.class_from_system_type) {
                        Il2CppClass* tc = slot.impl->api.class_from_system_type(
                            reinterpret_cast<Il2CppReflectionType*>(o));
                        const char* tnm =
                            (tc && slot.impl->api.class_get_name)
                                ? slot.impl->api.class_get_name(tc)
                                : "?";
                        std::fprintf(stderr, "type=%s", tnm ? tnm : "?");
                    } else {
                        std::fprintf(stderr, "obj=%s", onm ? onm : "?");
                    }
                } else if (a.kind == PROSCENIA_VAL_PTR) {
                    std::fprintf(stderr, "ptr=%p", a.as.ptr);
                } else {
                    std::fprintf(stderr, "k=%d", static_cast<int>(a.kind));
                }
            }
            std::fprintf(stderr, ") -> k=%d p=%p i=%d b=%d\n", static_cast<int>(result.kind),
                         result.kind == PROSCENIA_VAL_PTR ? result.as.ptr : nullptr,
                         result.kind == PROSCENIA_VAL_I32 ? result.as.i32 : 0,
                         result.kind == PROSCENIA_VAL_BOOL ? result.as.b : 0);
        }
    }
    if (st != PROSCENIA_SCRIPT_OK) {
        if (slot.impl->api.raise_exception && slot.impl->api.exception_from_name_msg &&
            slot.impl->api.get_corlib) {
            auto* ex = slot.impl->api.exception_from_name_msg(
                slot.impl->api.get_corlib(), "System", "NotSupportedException",
                err_buf[0] ? err_buf : "Proscenia icall failed");
            if (ex) slot.impl->api.raise_exception(ex);
        }
        result.kind = PROSCENIA_VAL_VOID;
    }
    return result;
}

uintptr_t result_to_gp(const IcallSlotData& slot, const proscenia_value_t& r) {
    switch (r.kind) {
        case PROSCENIA_VAL_VOID: return 0u;
        case PROSCENIA_VAL_BOOL: return r.as.b ? 1u : 0u;
        case PROSCENIA_VAL_I32: return static_cast<uintptr_t>(static_cast<uint32_t>(r.as.i32));
        case PROSCENIA_VAL_U32: return static_cast<uintptr_t>(r.as.u32);
        case PROSCENIA_VAL_I64: return static_cast<uintptr_t>(r.as.i64);
        case PROSCENIA_VAL_U64: return static_cast<uintptr_t>(r.as.u64);
        case PROSCENIA_VAL_PTR: return reinterpret_cast<uintptr_t>(r.as.ptr);
        case PROSCENIA_VAL_OBJECT: return static_cast<uintptr_t>(r.as.obj);
        case PROSCENIA_VAL_UTF8_VIEW: {
            if (!r.as.utf8.data || !slot.impl || !slot.impl->api.string_new_len) return 0u;
            Il2CppString* s =
                slot.impl->api.string_new_len(r.as.utf8.data, static_cast<uint32_t>(r.as.utf8.length));
            return reinterpret_cast<uintptr_t>(s);
        }
        default: return 0u;
    }
}

struct AbiVec2 { float x, y; };
struct AbiVec3 { float x, y, z; };
struct AbiVec4 { float x, y, z, w; };

template <size_t Slot>
uintptr_t trampoline_gp(uintptr_t g0, uintptr_t g1, uintptr_t g2, uintptr_t g3, uintptr_t g4,
                        uintptr_t g5, uintptr_t g6, uintptr_t g7, double f0, double f1, double f2,
                        double f3, double f4, double f5, double f6, double f7, uintptr_t s0,
                        uintptr_t s1, uintptr_t s2, uintptr_t s3, uintptr_t s4, uintptr_t s5,
                        uintptr_t s6, uintptr_t s7) {
    const uintptr_t gp[8] = {g0, g1, g2, g3, g4, g5, g6, g7};
    const double fp[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    const uintptr_t stk[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
    const auto& s = g_gp_slots[Slot];
    return result_to_gp(
        s, dispatch_icall_slot(s, gp, fp, reinterpret_cast<const uint8_t*>(stk), sizeof(stk)));
}

template <size_t Slot>
float trampoline_f32(uintptr_t g0, uintptr_t g1, uintptr_t g2, uintptr_t g3, uintptr_t g4,
                     uintptr_t g5, uintptr_t g6, uintptr_t g7, double f0, double f1, double f2,
                     double f3, double f4, double f5, double f6, double f7, uintptr_t s0,
                     uintptr_t s1, uintptr_t s2, uintptr_t s3, uintptr_t s4, uintptr_t s5,
                     uintptr_t s6, uintptr_t s7) {
    const uintptr_t gp[8] = {g0, g1, g2, g3, g4, g5, g6, g7};
    const double fp[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    const uintptr_t stk[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
    const auto r = dispatch_icall_slot(g_f32_slots[Slot], gp, fp,
                                       reinterpret_cast<const uint8_t*>(stk), sizeof(stk));
    if (r.kind == PROSCENIA_VAL_F32) return r.as.f32;
    if (r.kind == PROSCENIA_VAL_F64) return static_cast<float>(r.as.f64);
    if (r.kind == PROSCENIA_VAL_I32) return static_cast<float>(r.as.i32);
    return 0.0f;
}

template <size_t Slot>
double trampoline_f64(uintptr_t g0, uintptr_t g1, uintptr_t g2, uintptr_t g3, uintptr_t g4,
                      uintptr_t g5, uintptr_t g6, uintptr_t g7, double f0, double f1, double f2,
                      double f3, double f4, double f5, double f6, double f7, uintptr_t s0,
                      uintptr_t s1, uintptr_t s2, uintptr_t s3, uintptr_t s4, uintptr_t s5,
                      uintptr_t s6, uintptr_t s7) {
    const uintptr_t gp[8] = {g0, g1, g2, g3, g4, g5, g6, g7};
    const double fp[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    const uintptr_t stk[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
    const auto r = dispatch_icall_slot(g_f64_slots[Slot], gp, fp,
                                       reinterpret_cast<const uint8_t*>(stk), sizeof(stk));
    if (r.kind == PROSCENIA_VAL_F64) return r.as.f64;
    if (r.kind == PROSCENIA_VAL_F32) return static_cast<double>(r.as.f32);
    return 0.0;
}

template <size_t Slot>
AbiVec2 trampoline_vec2(uintptr_t g0, uintptr_t g1, uintptr_t g2, uintptr_t g3, uintptr_t g4,
                        uintptr_t g5, uintptr_t g6, uintptr_t g7, double f0, double f1, double f2,
                        double f3, double f4, double f5, double f6, double f7, uintptr_t s0,
                        uintptr_t s1, uintptr_t s2, uintptr_t s3, uintptr_t s4, uintptr_t s5,
                        uintptr_t s6, uintptr_t s7) {
    const uintptr_t gp[8] = {g0, g1, g2, g3, g4, g5, g6, g7};
    const double fp[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    const uintptr_t stk[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
    const auto r = dispatch_icall_slot(g_vec2_slots[Slot], gp, fp,
                                       reinterpret_cast<const uint8_t*>(stk), sizeof(stk));
    return AbiVec2{r.as.v2.x, r.as.v2.y};
}

template <size_t Slot>
AbiVec3 trampoline_vec3(uintptr_t g0, uintptr_t g1, uintptr_t g2, uintptr_t g3, uintptr_t g4,
                        uintptr_t g5, uintptr_t g6, uintptr_t g7, double f0, double f1, double f2,
                        double f3, double f4, double f5, double f6, double f7, uintptr_t s0,
                        uintptr_t s1, uintptr_t s2, uintptr_t s3, uintptr_t s4, uintptr_t s5,
                        uintptr_t s6, uintptr_t s7) {
    const uintptr_t gp[8] = {g0, g1, g2, g3, g4, g5, g6, g7};
    const double fp[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    const uintptr_t stk[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
    const auto r = dispatch_icall_slot(g_vec3_slots[Slot], gp, fp,
                                       reinterpret_cast<const uint8_t*>(stk), sizeof(stk));
    return AbiVec3{r.as.v3.x, r.as.v3.y, r.as.v3.z};
}

template <size_t Slot>
AbiVec4 trampoline_vec4(uintptr_t g0, uintptr_t g1, uintptr_t g2, uintptr_t g3, uintptr_t g4,
                        uintptr_t g5, uintptr_t g6, uintptr_t g7, double f0, double f1, double f2,
                        double f3, double f4, double f5, double f6, double f7, uintptr_t s0,
                        uintptr_t s1, uintptr_t s2, uintptr_t s3, uintptr_t s4, uintptr_t s5,
                        uintptr_t s6, uintptr_t s7) {
    const uintptr_t gp[8] = {g0, g1, g2, g3, g4, g5, g6, g7};
    const double fp[8] = {f0, f1, f2, f3, f4, f5, f6, f7};
    const uintptr_t stk[8] = {s0, s1, s2, s3, s4, s5, s6, s7};
    const auto r = dispatch_icall_slot(g_vec4_slots[Slot], gp, fp,
                                       reinterpret_cast<const uint8_t*>(stk), sizeof(stk));
    return AbiVec4{r.as.v4.x, r.as.v4.y, r.as.v4.z, r.as.v4.w};
}

template <size_t... Is>
constexpr std::array<Il2CppMethodPointer, sizeof...(Is)> make_gp_table(std::index_sequence<Is...>) {
    return {reinterpret_cast<Il2CppMethodPointer>(&trampoline_gp<Is>)...};
}
template <size_t... Is>
constexpr std::array<Il2CppMethodPointer, sizeof...(Is)> make_f32_table(std::index_sequence<Is...>) {
    return {reinterpret_cast<Il2CppMethodPointer>(&trampoline_f32<Is>)...};
}
template <size_t... Is>
constexpr std::array<Il2CppMethodPointer, sizeof...(Is)> make_f64_table(std::index_sequence<Is...>) {
    return {reinterpret_cast<Il2CppMethodPointer>(&trampoline_f64<Is>)...};
}
template <size_t... Is>
constexpr std::array<Il2CppMethodPointer, sizeof...(Is)> make_vec2_table(std::index_sequence<Is...>) {
    return {reinterpret_cast<Il2CppMethodPointer>(&trampoline_vec2<Is>)...};
}
template <size_t... Is>
constexpr std::array<Il2CppMethodPointer, sizeof...(Is)> make_vec3_table(std::index_sequence<Is...>) {
    return {reinterpret_cast<Il2CppMethodPointer>(&trampoline_vec3<Is>)...};
}
template <size_t... Is>
constexpr std::array<Il2CppMethodPointer, sizeof...(Is)> make_vec4_table(std::index_sequence<Is...>) {
    return {reinterpret_cast<Il2CppMethodPointer>(&trampoline_vec4<Is>)...};
}

const auto kGpTrampolines = make_gp_table(std::make_index_sequence<kMaxGpSlots>{});
const auto kF32Trampolines = make_f32_table(std::make_index_sequence<kMaxF32Slots>{});
const auto kF64Trampolines = make_f64_table(std::make_index_sequence<kMaxF64Slots>{});
const auto kVec2Trampolines = make_vec2_table(std::make_index_sequence<kMaxVec2Slots>{});
const auto kVec3Trampolines = make_vec3_table(std::make_index_sequence<kMaxVec3Slots>{});
const auto kVec4Trampolines = make_vec4_table(std::make_index_sequence<kMaxVec4Slots>{});

Il2CppImpl* get_impl(proscenia_script_host_t* host) noexcept {
    return host ? static_cast<Il2CppImpl*>(host->impl) : nullptr;
}

Il2CppClass* find_class_in_image(Il2CppImpl* impl, const Il2CppImage* image, const char* ns,
                                 const char* name) {
    if (!impl || !image || !name || !name[0]) return nullptr;
    std::string_view nv(name);
    // Support nested class notation ("Outer+Inner" or "Outer/Inner").
    const size_t sep = nv.find_first_of("+/");
    if (sep == std::string_view::npos) {
        return impl->api.class_from_name(image, ns ? ns : "", name);
    }
    std::string outer_name(nv.substr(0u, sep));
    Il2CppClass* cur = impl->api.class_from_name(image, ns ? ns : "", outer_name.c_str());
    size_t pos = sep + 1u;
    while (cur && pos < nv.size()) {
        const size_t next = nv.find_first_of("+/", pos);
        const std::string_view part =
            (next == std::string_view::npos) ? nv.substr(pos) : nv.substr(pos, next - pos);
        Il2CppClass* found = nullptr;
        void* iter = nullptr;
        while (Il2CppClass* nested = impl->api.class_get_nested_types(cur, &iter)) {
            const char* nname = impl->api.class_get_name(nested);
            if (nname && part == nname) {
                found = nested;
                break;
            }
        }
        cur = found;
        if (next == std::string_view::npos) break;
        pos = next + 1u;
    }
    return cur;
}

Il2CppClass* find_class_any_image(Il2CppImpl* impl, const char* ns, const char* name) {
    if (!impl) return nullptr;
    for (const Il2CppImage* img : impl->all_images) {
        if (Il2CppClass* c = find_class_in_image(impl, img, ns, name)) {
            return c;
        }
    }
    return nullptr;
}

FieldInfo* find_field_recursive(Il2CppImpl* impl, Il2CppClass* klass, const char* field_name) {
    if (!impl || !klass || !field_name) return nullptr;
    for (Il2CppClass* c = klass; c; c = impl->api.class_get_parent(c)) {
        if (FieldInfo* f = impl->api.class_get_field_from_name(c, field_name)) {
            return f;
        }
    }
    return nullptr;
}

ParamPlan classify_il2cpp_param(Il2CppImpl* impl, const Il2CppType* t) {
    ParamPlan pp{};
    if (!impl || !t) return pp;
    if (impl->api.type_is_byref(t)) {
        pp.kind = ParamAbiKind::GpPtr;
        return pp;
    }
    const int et = impl->api.type_get_type(t);
    switch (et) {
        case kElemBoolean: pp.kind = ParamAbiKind::GpBool; return pp;
        case kElemI1:
        case kElemI2:
        case kElemI4: pp.kind = ParamAbiKind::GpI32; return pp;
        case kElemU1:
        case kElemU2:
        case kElemChar:
        case kElemU4: pp.kind = ParamAbiKind::GpU32; return pp;
        case kElemI8: pp.kind = ParamAbiKind::GpI64; return pp;
        case kElemU8: pp.kind = ParamAbiKind::GpU64; return pp;
        case kElemR4: pp.kind = ParamAbiKind::FpF32; return pp;
        case kElemR8: pp.kind = ParamAbiKind::FpF64; return pp;
        case kElemString: pp.kind = ParamAbiKind::GpString; return pp;
        case kElemPtr:
        case kElemByRef:
        case kElemI:
        case kElemU: pp.kind = ParamAbiKind::GpPtr; return pp;
        case kElemValueType: {
            Il2CppClass* vk = impl->api.class_from_il2cpp_type(t);
            if (vk) {
                if (impl->api.class_is_enum(vk)) {
                    const Il2CppType* bt = impl->api.class_enum_basetype(vk);
                    return bt ? classify_il2cpp_param(impl, bt) : ParamPlan{ParamAbiKind::GpI32, 4};
                }
                const char* ns = impl->api.class_get_namespace(vk);
                const char* nm = impl->api.class_get_name(vk);
                if (ns && nm && std::strcmp(ns, "UnityEngine") == 0) {
                    if (std::strcmp(nm, "Vector2") == 0) return {ParamAbiKind::FpVec2, 8};
                    if (std::strcmp(nm, "Vector3") == 0) return {ParamAbiKind::FpVec3, 12};
                    if (std::strcmp(nm, "Vector4") == 0 || std::strcmp(nm, "Color") == 0 ||
                        std::strcmp(nm, "Rect") == 0) {
                        return {ParamAbiKind::FpVec4, 16};
                    }
                    if (std::strcmp(nm, "Quaternion") == 0) return {ParamAbiKind::FpQuat, 16};
                }
                uint32_t align = 0;
                const int32_t sz = impl->api.class_value_size(vk, &align);
                if (sz == 4) return {ParamAbiKind::GpI32, 4};
                if (sz > 0 && sz <= 8) return {ParamAbiKind::GpStructSmall1, static_cast<uint16_t>(sz)};
                if (sz > 8 && sz <= 16) return {ParamAbiKind::GpStructSmall2, static_cast<uint16_t>(sz)};
                return {ParamAbiKind::GpStructIndirect, static_cast<uint16_t>(std::max(0, sz))};
            }
            pp.kind = ParamAbiKind::GpObject;
            return pp;
        }
        default:
            pp.kind = ParamAbiKind::GpObject;
            return pp;
    }
}

RetAbiKind classify_il2cpp_return(Il2CppImpl* impl, const Il2CppType* t) {
    if (!impl || !t) return RetAbiKind::Gp;
    const int et = impl->api.type_get_type(t);
    if (et == kElemR4) return RetAbiKind::F32;
    if (et == kElemR8) return RetAbiKind::F64;
    if (et == kElemValueType) {
        Il2CppClass* vk = impl->api.class_from_il2cpp_type(t);
        if (vk && !impl->api.class_is_enum(vk)) {
            const char* ns = impl->api.class_get_namespace(vk);
            const char* nm = impl->api.class_get_name(vk);
            if (ns && nm && std::strcmp(ns, "UnityEngine") == 0) {
                if (std::strcmp(nm, "Vector2") == 0) return RetAbiKind::Vec2;
                if (std::strcmp(nm, "Vector3") == 0) return RetAbiKind::Vec3;
                if (std::strcmp(nm, "Vector4") == 0 || std::strcmp(nm, "Color") == 0 ||
                    std::strcmp(nm, "Rect") == 0 || std::strcmp(nm, "Quaternion") == 0) {
                    return RetAbiKind::Vec4;
                }
            }
        }
    }
    return RetAbiKind::Gp;
}

Il2CppMethodPointer alloc_trampoline(IcallSlotData&& data) {
    std::lock_guard<std::mutex> lock(g_trampoline_mu);
    switch (data.ret_kind) {
        case RetAbiKind::Gp:
            if (g_gp_used >= kMaxGpSlots) return nullptr;
            g_gp_slots[g_gp_used] = std::move(data);
            return kGpTrampolines[g_gp_used++];
        case RetAbiKind::F32:
            if (g_f32_used >= kMaxF32Slots) return nullptr;
            g_f32_slots[g_f32_used] = std::move(data);
            return kF32Trampolines[g_f32_used++];
        case RetAbiKind::F64:
            if (g_f64_used >= kMaxF64Slots) return nullptr;
            g_f64_slots[g_f64_used] = std::move(data);
            return kF64Trampolines[g_f64_used++];
        case RetAbiKind::Vec2:
            if (g_vec2_used >= kMaxVec2Slots) return nullptr;
            g_vec2_slots[g_vec2_used] = std::move(data);
            return kVec2Trampolines[g_vec2_used++];
        case RetAbiKind::Vec3:
            if (g_vec3_used >= kMaxVec3Slots) return nullptr;
            g_vec3_slots[g_vec3_used] = std::move(data);
            return kVec3Trampolines[g_vec3_used++];
        case RetAbiKind::Vec4:
            if (g_vec4_used >= kMaxVec4Slots) return nullptr;
            g_vec4_slots[g_vec4_used] = std::move(data);
            return kVec4Trampolines[g_vec4_used++];
    }
    return nullptr;
}

std::string resolve_game_assembly_path(const proscenia_script_host_config_t* cfg) {
    std::error_code ec;
    if (cfg->bcl_dir_utf8 && cfg->bcl_dir_utf8[0] != '\0') {
        const fs::path p(cfg->bcl_dir_utf8);
        if (fs::is_regular_file(p, ec)) return p.string();
    }
    if (cfg->game_data_utf8 && cfg->game_data_utf8[0] != '\0') {
        const fs::path dd(cfg->game_data_utf8);
        const std::vector<fs::path> candidates = {
            dd.parent_path().parent_path() / "Frameworks" / "GameAssembly.dylib",
            dd.parent_path() / "GameAssembly.dylib",
            dd.parent_path() / "GameAssembly.so",
            dd / "GameAssembly.dylib",
        };
        for (const auto& c : candidates) {
            if (fs::is_regular_file(c, ec)) return c.string();
        }
    }
    return {};
}

bool load_il2cpp_api(Il2CppApi& api, const std::string& dylib_path, proscenia_error_buf_t* out_err) {
#if defined(_WIN32)
    (void)api;
    (void)dylib_path;
    set_err(out_err, "native IL2CPP dlopen backend not implemented on Windows");
    return false;
#else
    api.dl = dlopen(dylib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!api.dl) {
        const char* de = dlerror();
        set_err(out_err, std::string("dlopen failed for ") + dylib_path + ": " + (de ? de : ""));
        return false;
    }
#define REQ_SYM(field, sym)                                                                    \
    if (!load_sym(api.dl, sym, api.field)) {                                                   \
        set_err(out_err, std::string("missing required IL2CPP export: ") + sym);               \
        return false;                                                                          \
    }
#define OPT_SYM(field, sym) (void)load_sym(api.dl, sym, api.field)

    REQ_SYM(init, "il2cpp_init");
    REQ_SYM(shutdown, "il2cpp_shutdown");
    REQ_SYM(set_data_dir, "il2cpp_set_data_dir");
    OPT_SYM(set_config_dir, "il2cpp_set_config_dir");
    OPT_SYM(set_temp_dir, "il2cpp_set_temp_dir");
    OPT_SYM(set_commandline_arguments, "il2cpp_set_commandline_arguments");
    OPT_SYM(register_log_callback, "il2cpp_register_log_callback");
    OPT_SYM(set_find_plugin_callback, "il2cpp_set_find_plugin_callback");

    REQ_SYM(add_internal_call, "il2cpp_add_internal_call");
    OPT_SYM(resolve_icall, "il2cpp_resolve_icall");

    REQ_SYM(domain_get, "il2cpp_domain_get");
    REQ_SYM(domain_get_assemblies, "il2cpp_domain_get_assemblies");
    REQ_SYM(assembly_get_image, "il2cpp_assembly_get_image");
    REQ_SYM(get_corlib, "il2cpp_get_corlib");
    REQ_SYM(image_get_name, "il2cpp_image_get_name");

    REQ_SYM(class_from_name, "il2cpp_class_from_name");
    REQ_SYM(class_from_il2cpp_type, "il2cpp_class_from_il2cpp_type");
    REQ_SYM(class_from_system_type, "il2cpp_class_from_system_type");
    REQ_SYM(class_get_nested_types, "il2cpp_class_get_nested_types");
    REQ_SYM(class_get_methods, "il2cpp_class_get_methods");
    REQ_SYM(class_get_method_from_name, "il2cpp_class_get_method_from_name");
    REQ_SYM(class_get_fields, "il2cpp_class_get_fields");
    REQ_SYM(class_get_field_from_name, "il2cpp_class_get_field_from_name");
    REQ_SYM(class_get_parent, "il2cpp_class_get_parent");
    REQ_SYM(class_get_name, "il2cpp_class_get_name");
    REQ_SYM(class_get_namespace, "il2cpp_class_get_namespace");
    REQ_SYM(class_is_valuetype, "il2cpp_class_is_valuetype");
    REQ_SYM(class_is_enum, "il2cpp_class_is_enum");
    OPT_SYM(class_is_interface, "il2cpp_class_is_interface");
    OPT_SYM(class_get_flags, "il2cpp_class_get_flags");
    REQ_SYM(class_is_assignable_from, "il2cpp_class_is_assignable_from");
    REQ_SYM(class_enum_basetype, "il2cpp_class_enum_basetype");
    REQ_SYM(class_get_element_class, "il2cpp_class_get_element_class");
    REQ_SYM(class_instance_size, "il2cpp_class_instance_size");
    REQ_SYM(class_value_size, "il2cpp_class_value_size");
    REQ_SYM(class_get_type, "il2cpp_class_get_type");
    OPT_SYM(runtime_class_init, "il2cpp_runtime_class_init");

    REQ_SYM(method_get_name, "il2cpp_method_get_name");
    REQ_SYM(method_get_param_count, "il2cpp_method_get_param_count");
    REQ_SYM(method_get_param, "il2cpp_method_get_param");
    REQ_SYM(method_get_return_type, "il2cpp_method_get_return_type");
    REQ_SYM(method_is_instance, "il2cpp_method_is_instance");
    REQ_SYM(method_get_flags, "il2cpp_method_get_flags");
    REQ_SYM(method_get_class, "il2cpp_method_get_class");

    REQ_SYM(field_get_name, "il2cpp_field_get_name");
    REQ_SYM(field_get_flags, "il2cpp_field_get_flags");
    REQ_SYM(field_get_offset, "il2cpp_field_get_offset");
    REQ_SYM(field_get_type, "il2cpp_field_get_type");
    REQ_SYM(field_get_value, "il2cpp_field_get_value");
    REQ_SYM(field_set_value, "il2cpp_field_set_value");
    REQ_SYM(field_set_value_object, "il2cpp_field_set_value_object");
    OPT_SYM(field_has_attribute, "il2cpp_field_has_attribute");

    REQ_SYM(type_get_type, "il2cpp_type_get_type");
    REQ_SYM(type_is_byref, "il2cpp_type_is_byref");
    REQ_SYM(type_get_class_or_element_class, "il2cpp_type_get_class_or_element_class");
    OPT_SYM(type_get_name, "il2cpp_type_get_name");
    OPT_SYM(type_get_object, "il2cpp_type_get_object");

    REQ_SYM(object_new, "il2cpp_object_new");
    REQ_SYM(object_get_class, "il2cpp_object_get_class");
    REQ_SYM(object_unbox, "il2cpp_object_unbox");
    REQ_SYM(value_box, "il2cpp_value_box");
    REQ_SYM(object_header_size, "il2cpp_object_header_size");
    REQ_SYM(array_object_header_size, "il2cpp_array_object_header_size");

    REQ_SYM(runtime_invoke, "il2cpp_runtime_invoke");
    OPT_SYM(runtime_object_init_exception, "il2cpp_runtime_object_init_exception");

    REQ_SYM(string_new_len, "il2cpp_string_new_len");
    REQ_SYM(string_chars, "il2cpp_string_chars");
    REQ_SYM(string_length, "il2cpp_string_length");

    REQ_SYM(array_new, "il2cpp_array_new");
    REQ_SYM(array_length, "il2cpp_array_length");
    REQ_SYM(array_element_size, "il2cpp_array_element_size");

    REQ_SYM(gchandle_new, "il2cpp_gchandle_new");
    REQ_SYM(gchandle_new_weakref, "il2cpp_gchandle_new_weakref");
    REQ_SYM(gchandle_get_target, "il2cpp_gchandle_get_target");
    REQ_SYM(gchandle_free, "il2cpp_gchandle_free");
    REQ_SYM(gc_collect, "il2cpp_gc_collect");
    OPT_SYM(gc_wbarrier_set_field, "il2cpp_gc_wbarrier_set_field");
    OPT_SYM(gc_get_used_size, "il2cpp_gc_get_used_size");

    OPT_SYM(format_exception, "il2cpp_format_exception");
    OPT_SYM(format_stack_trace, "il2cpp_format_stack_trace");
    OPT_SYM(raise_exception, "il2cpp_raise_exception");
    OPT_SYM(exception_from_name_msg, "il2cpp_exception_from_name_msg");

    OPT_SYM(thread_attach, "il2cpp_thread_attach");
    OPT_SYM(thread_detach, "il2cpp_thread_detach");
    OPT_SYM(thread_current, "il2cpp_thread_current");
    OPT_SYM(free_mem, "il2cpp_free");

#undef REQ_SYM
#undef OPT_SYM
    return true;
#endif
}

void format_il2cpp_exception(Il2CppImpl* impl, Il2CppException* exc, const char* prefix,
                             proscenia_error_buf_t* out_err) {
    if (!out_err || !out_err->data || out_err->capacity == 0u) return;
    // Try Exception.ToString() first so InnerException chains and stack traces are included.
    if (impl && exc && impl->api.object_get_class && impl->api.class_get_method_from_name &&
        impl->api.runtime_invoke && impl->api.string_chars && impl->api.string_length) {
        static thread_local bool in_to_string = false;
        if (!in_to_string) {
            in_to_string = true;
            Il2CppClass* ecls = impl->api.object_get_class(reinterpret_cast<Il2CppObject*>(exc));
            const MethodInfo* m_ts = nullptr;
            for (Il2CppClass* c = ecls; c && !m_ts; c = impl->api.class_get_parent(c)) {
                m_ts = impl->api.class_get_method_from_name(c, "ToString", 0);
            }
            if (m_ts) {
                Il2CppException* exc2 = nullptr;
                Il2CppObject* s_obj = impl->api.runtime_invoke(m_ts, exc, nullptr, &exc2);
                if (!exc2 && s_obj) {
                    auto* s = reinterpret_cast<Il2CppString*>(s_obj);
                    const std::string detail =
                        utf16_to_utf8(impl->api.string_chars(s), impl->api.string_length(s));
                    in_to_string = false;
                    if (!detail.empty()) {
                        std::snprintf(out_err->data, out_err->capacity, "%s: %s",
                                      prefix ? prefix : "il2cpp exception", detail.c_str());
                        return;
                    }
                }
            }
            in_to_string = false;
        }
    }
    char msg[1024] = {};
    char st[1024] = {};
    if (impl && exc && impl->api.format_exception) {
        impl->api.format_exception(exc, msg, sizeof(msg));
    }
    if (impl && exc && impl->api.format_stack_trace) {
        impl->api.format_stack_trace(exc, st, sizeof(st));
    }
    std::snprintf(out_err->data, out_err->capacity, "%s: %s%s%s",
                  prefix ? prefix : "il2cpp exception", msg[0] ? msg : "(no message)",
                  st[0] ? "\n" : "", st);
}

// ---------------------------------------------------------------------------
// proscenia_script_host_vtable_t implementation
// ---------------------------------------------------------------------------

void il2_destroy(proscenia_script_host_t* host) {
    if (!host) return;
    auto* impl = get_impl(host);
    if (impl) {
        if (impl->initialized && impl->owns_il2cpp_lifetime && impl->api.shutdown) {
            impl->api.shutdown();
        }
        if (g_active_il2cpp_impl == impl) g_active_il2cpp_impl = nullptr;
        delete impl;
    }
    delete host;
}

proscenia_script_status_t il2_init(proscenia_script_host_t* host,
                                   const proscenia_script_host_config_t* config,
                                   proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !config) {
        set_err(out_err, "invalid arguments to il2cpp init");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (config->abi_version != PROSCENIA_SCRIPT_ABI_VERSION) {
        set_err(out_err, "ABI version mismatch in il2cpp init");
        return PROSCENIA_SCRIPT_ERR_ABI_MISMATCH;
    }
    if (impl->initialized) return PROSCENIA_SCRIPT_OK;

    impl->log_fn = config->log_fn;
    impl->log_user_data = config->log_user_data;
    if (config->game_data_utf8) {
        impl->game_data_dir = config->game_data_utf8;
        const fs::path dd(impl->game_data_dir);
        std::error_code ec;
        const fs::path mac_plugins = dd.parent_path().parent_path() / "PlugIns";
        if (fs::is_directory(mac_plugins, ec)) {
            impl->plugins_dir = mac_plugins.string();
        } else if (fs::is_directory(dd / "Plugins", ec)) {
            impl->plugins_dir = (dd / "Plugins").string();
        }
    }

    const std::string ga_path = resolve_game_assembly_path(config);
    if (ga_path.empty()) {
        set_err(out_err, "could not locate GameAssembly.dylib for IL2CPP backend");
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    if (!load_il2cpp_api(impl->api, ga_path, out_err)) {
        return PROSCENIA_SCRIPT_ERR_IO;
    }

    g_active_il2cpp_impl = impl;

    std::error_code ec;
    const fs::path il2_data = fs::path(impl->game_data_dir) / "il2cpp_data";
    if (fs::is_directory(il2_data, ec)) {
        impl->api.set_data_dir(il2_data.string().c_str());
        const fs::path etc_dir = il2_data / "etc";
        if (impl->api.set_config_dir && fs::is_directory(etc_dir, ec)) {
            impl->api.set_config_dir(etc_dir.string().c_str());
        }
    } else if (!impl->game_data_dir.empty()) {
        impl->api.set_data_dir(impl->game_data_dir.c_str());
    }
    if (impl->api.set_temp_dir) {
        const fs::path tmp = fs::temp_directory_path(ec);
        if (!ec && !tmp.empty()) {
            impl->api.set_temp_dir(tmp.string().c_str());
        }
    }
    if (impl->api.register_log_callback) {
        impl->api.register_log_callback(&il2cpp_log_bridge);
    }
    if (impl->api.set_find_plugin_callback) {
        impl->api.set_find_plugin_callback(&il2cpp_find_plugin_bridge);
    }

    const int ok = impl->api.init("proscenia");
    if (!ok) {
        set_err(out_err, "il2cpp_init(\"proscenia\") returned 0");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    impl->owns_il2cpp_lifetime = true;
    impl->domain = impl->api.domain_get();
    if (!impl->domain) {
        set_err(out_err, "il2cpp_domain_get() returned null after init");
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }

    size_t asm_count = 0;
    const Il2CppAssembly** asms = impl->api.domain_get_assemblies(impl->domain, &asm_count);
    impl->stats.loaded_assemblies = static_cast<uint64_t>(asm_count);
    for (size_t i = 0; i < asm_count; ++i) {
        const Il2CppImage* img = asms[i] ? impl->api.assembly_get_image(asms[i]) : nullptr;
        if (!img) continue;
        impl->all_images.push_back(img);
        const char* nm = impl->api.image_get_name(img);
        if (!nm || !nm[0]) continue;
        std::string s(nm);
        impl->images_by_name.emplace(s, img);
        if (s.size() > 4u && s.ends_with(".dll")) {
            impl->images_by_name.emplace(s.substr(0u, s.size() - 4u), img);
        }
    }

    const Il2CppImage* corlib = impl->api.get_corlib();
    if (corlib) {
        impl->images_by_name.emplace("mscorlib", corlib);
        impl->images_by_name.emplace("mscorlib.dll", corlib);
        impl->images_by_name.emplace("System.Private.CoreLib", corlib);
        impl->cls_object = impl->api.class_from_name(corlib, "System", "Object");
        impl->cls_string = impl->api.class_from_name(corlib, "System", "String");
        impl->cls_byte = impl->api.class_from_name(corlib, "System", "Byte");
        impl->cls_sbyte = impl->api.class_from_name(corlib, "System", "SByte");
        impl->cls_int16 = impl->api.class_from_name(corlib, "System", "Int16");
        impl->cls_uint16 = impl->api.class_from_name(corlib, "System", "UInt16");
        impl->cls_char = impl->api.class_from_name(corlib, "System", "Char");
        impl->cls_int32 = impl->api.class_from_name(corlib, "System", "Int32");
        impl->cls_uint32 = impl->api.class_from_name(corlib, "System", "UInt32");
        impl->cls_int64 = impl->api.class_from_name(corlib, "System", "Int64");
        impl->cls_uint64 = impl->api.class_from_name(corlib, "System", "UInt64");
        impl->cls_single = impl->api.class_from_name(corlib, "System", "Single");
        impl->cls_double = impl->api.class_from_name(corlib, "System", "Double");
        impl->cls_boolean = impl->api.class_from_name(corlib, "System", "Boolean");
    }

    if (auto it = impl->images_by_name.find("UnityEngine.CoreModule");
        it != impl->images_by_name.end()) {
        impl->cls_unity_object = impl->api.class_from_name(it->second, "UnityEngine", "Object");
        impl->cls_serialize_field =
            impl->api.class_from_name(it->second, "UnityEngine", "SerializeField");
        impl->cls_serialize_ref =
            impl->api.class_from_name(it->second, "UnityEngine", "SerializeReference");
    }

    impl->initialized = true;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_shutdown(proscenia_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_OK;
    if (impl->owns_il2cpp_lifetime && impl->api.shutdown) {
        impl->api.shutdown();
        impl->owns_il2cpp_lifetime = false;
    }
    impl->initialized = false;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_register_icall(proscenia_script_host_t* host,
                                             const char* signature_utf8, proscenia_icall_fn fn,
                                             void* user_data) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !signature_utf8 || !fn) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const std::string sig(signature_utf8);
    {
        std::lock_guard<std::mutex> lock(impl->mu);
        impl->icalls[sig] = RegisteredIcallEntry{fn, user_data};
    }

    // Parse "Namespace.Class::Method" (optional "(Params...)" stripped for class lookup).
    const size_t sep = sig.find("::");
    if (sep == std::string::npos || sep == 0u || sep + 2u >= sig.size()) {
        return PROSCENIA_SCRIPT_OK;
    }
    const std::string full_cls = sig.substr(0u, sep);
    std::string method_part = sig.substr(sep + 2u);
    const size_t lparen = method_part.find('(');
    const bool has_explicit_params = (lparen != std::string::npos);
    const std::string method_name =
        has_explicit_params ? method_part.substr(0u, lparen) : method_part;

    // Split namespace and class name (handle nested '+'/'/' before looking for last '.').
    const size_t nest = full_cls.find_first_of("+/");
    const size_t dot = full_cls.rfind('.', nest == std::string::npos ? std::string::npos : nest);
    const std::string ns = (dot == std::string::npos) ? std::string{} : full_cls.substr(0u, dot);
    const std::string cls_name =
        (dot == std::string::npos) ? full_cls : full_cls.substr(dot + 1u);

    Il2CppClass* klass = find_class_any_image(impl, ns.c_str(), cls_name.c_str());
    if (!klass) {
        // Class not present in this game's stripped IL2CPP metadata; skip trampoline allocation.
        return PROSCENIA_SCRIPT_OK;
    }

    // Collect matching methods (preferring extern/internal-call methods, impl flag 0x1000).
    std::vector<const MethodInfo*> matching;
    void* iter = nullptr;
    while (const MethodInfo* m = impl->api.class_get_methods(klass, &iter)) {
        const char* mn = impl->api.method_get_name(m);
        if (!mn || method_name != mn) continue;
        uint32_t iflags = 0;
        (void)impl->api.method_get_flags(m, &iflags);
        // MethodImplAttributes.InternalCall == 0x1000
        if ((iflags & 0x1000u) != 0u) {
            matching.push_back(m);
        }
    }
    if (matching.empty()) {
        // Fallback: match any method with the name (some generated shims omit InternalCall flag).
        iter = nullptr;
        while (const MethodInfo* m = impl->api.class_get_methods(klass, &iter)) {
            const char* mn = impl->api.method_get_name(m);
            if (mn && method_name == mn) {
                matching.push_back(m);
            }
        }
    }
    if (matching.empty()) {
        return PROSCENIA_SCRIPT_OK;
    }

    auto bind_method = [&](const MethodInfo* m, const std::string& reg_name) {
        IcallSlotData slot{};
        slot.host = host;
        slot.impl = impl;
        slot.fn = fn;
        slot.user_data = user_data;
        slot.signature = reg_name;
        if (impl->api.method_is_instance(m)) {
            slot.params.push_back(ParamPlan{ParamAbiKind::GpObject, 8u});
        }
        const uint32_t pcnt = impl->api.method_get_param_count(m);
        for (uint32_t i = 0; i < pcnt; ++i) {
            slot.params.push_back(classify_il2cpp_param(impl, impl->api.method_get_param(m, i)));
        }
        slot.ret_kind = classify_il2cpp_return(impl, impl->api.method_get_return_type(m));
        Il2CppMethodPointer tramp = alloc_trampoline(std::move(slot));
        if (tramp) {
            impl->api.add_internal_call(reg_name.c_str(), tramp);
        }
    };

    if (matching.size() == 1u || has_explicit_params) {
        bind_method(matching[0], sig);
        return PROSCENIA_SCRIPT_OK;
    }

    // Multiple overloads exist: register both bare name (primary) and each qualified overload.
    bind_method(matching[0], sig);
    if (impl->api.type_get_name) {
        for (const MethodInfo* m : matching) {
            std::string qual = full_cls + "::" + method_name + "(";
            const uint32_t pcnt = impl->api.method_get_param_count(m);
            for (uint32_t i = 0; i < pcnt; ++i) {
                if (i > 0u) qual.push_back(',');
                char* tn = impl->api.type_get_name(impl->api.method_get_param(m, i));
                if (tn) {
                    qual.append(tn);
                    if (impl->api.free_mem) impl->api.free_mem(tn);
                }
            }
            qual.push_back(')');
            bind_method(m, qual);
        }
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_invoke_icall(proscenia_script_host_t* host,
                                           const char* signature_utf8, uint32_t argc,
                                           const proscenia_value_t* argv,
                                           proscenia_value_t* out_result,
                                           proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !signature_utf8) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    RegisteredIcallEntry entry{};
    {
        std::lock_guard<std::mutex> lock(impl->mu);
        auto it = impl->icalls.find(signature_utf8);
        if (it == impl->icalls.end()) {
            set_err(out_err, std::string("icall not found: ") + signature_utf8);
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        }
        entry = it->second;
    }
    ++impl->stats.icall_invokes;
    return entry.fn(entry.user_data, host, argc, argv, out_result, out_err);
}

proscenia_script_status_t il2_load_assembly_bytes(proscenia_script_host_t* host,
                                                  const char* assembly_name_utf8,
                                                  const uint8_t* /*bytes*/, size_t /*size*/,
                                                  proscenia_vm_assembly_t* out_assembly,
                                                  proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !assembly_name_utf8 || !out_assembly) {
        set_err(out_err, "invalid arguments to il2cpp load_assembly_bytes");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    std::string key(assembly_name_utf8);
    if (auto it = impl->images_by_name.find(key); it != impl->images_by_name.end()) {
        *out_assembly = static_cast<proscenia_vm_assembly_t>(reinterpret_cast<uintptr_t>(it->second));
        return PROSCENIA_SCRIPT_OK;
    }
    if (key.size() > 4u && key.ends_with(".dll")) {
        if (auto it = impl->images_by_name.find(key.substr(0u, key.size() - 4u));
            it != impl->images_by_name.end()) {
            *out_assembly =
                static_cast<proscenia_vm_assembly_t>(reinterpret_cast<uintptr_t>(it->second));
            return PROSCENIA_SCRIPT_OK;
        }
    }
    set_err(out_err, std::string("IL2CPP assembly not found: ") + key);
    return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
}

proscenia_script_status_t il2_load_assembly_file(proscenia_script_host_t* host,
                                                 const char* path_utf8,
                                                 proscenia_vm_assembly_t* out_assembly,
                                                 proscenia_error_buf_t* out_err) {
    if (!path_utf8) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    const std::string stem = fs::path(path_utf8).stem().string();
    return il2_load_assembly_bytes(host, stem.c_str(), nullptr, 0u, out_assembly, out_err);
}

proscenia_script_status_t il2_find_class(proscenia_script_host_t* host,
                                         proscenia_vm_assembly_t assembly,
                                         const char* namespace_utf8, const char* class_name_utf8,
                                         proscenia_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !class_name_utf8 || !out_class) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    Il2CppClass* klass = nullptr;
    if (assembly != PROSCENIA_VM_HANDLE_NULL) {
        const auto* img = reinterpret_cast<const Il2CppImage*>(static_cast<uintptr_t>(assembly));
        klass = find_class_in_image(impl, img, namespace_utf8, class_name_utf8);
    } else {
        klass = find_class_any_image(impl, namespace_utf8, class_name_utf8);
    }
    if (!klass) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_class = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(klass));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_find_method(proscenia_script_host_t* host,
                                          proscenia_vm_class_t klass_h,
                                          const char* method_name_utf8, uint32_t param_count,
                                          proscenia_vm_method_t* out_method) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || klass_h == PROSCENIA_VM_HANDLE_NULL || !method_name_utf8 ||
        !out_method) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* klass = reinterpret_cast<Il2CppClass*>(static_cast<uintptr_t>(klass_h));
    Il2CppImpl::MethodCacheKey key{static_cast<uintptr_t>(klass_h), method_name_utf8, param_count};
    if (auto it = impl->method_cache.find(key); it != impl->method_cache.end()) {
        if (!it->second) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        *out_method = static_cast<proscenia_vm_method_t>(reinterpret_cast<uintptr_t>(it->second));
        return PROSCENIA_SCRIPT_OK;
    }
    const int pcnt = (param_count == UINT32_MAX) ? -1 : static_cast<int>(param_count);
    for (Il2CppClass* c = klass; c; c = impl->api.class_get_parent(c)) {
        if (const MethodInfo* m = impl->api.class_get_method_from_name(c, method_name_utf8, pcnt)) {
            impl->method_cache.emplace(std::move(key), m);
            *out_method = static_cast<proscenia_vm_method_t>(reinterpret_cast<uintptr_t>(m));
            return PROSCENIA_SCRIPT_OK;
        }
    }
    impl->method_cache.emplace(std::move(key), nullptr);
    return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
}

proscenia_script_status_t il2_create_object(proscenia_script_host_t* host,
                                            proscenia_vm_class_t klass_h,
                                            proscenia_vm_object_t* out_object,
                                            proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || klass_h == PROSCENIA_VM_HANDLE_NULL || !out_object) {
        set_err(out_err, "invalid arguments to il2cpp create_object");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* klass = reinterpret_cast<Il2CppClass*>(static_cast<uintptr_t>(klass_h));
    Il2CppObject* obj = impl->api.object_new(klass);
    if (!obj) {
        set_err(out_err, "il2cpp_object_new returned null");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_object = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(obj));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_retain_handle(proscenia_script_host_t* host,
                                            proscenia_vm_object_t obj, int32_t is_weak,
                                            proscenia_vm_gc_handle_t* out_handle) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !out_handle) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    const uintptr_t gh = is_weak ? impl->api.gchandle_new_weakref(o, false)
                                 : impl->api.gchandle_new(o, false);
    if (gh == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    *out_handle = static_cast<proscenia_vm_gc_handle_t>(gh);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_release_handle(proscenia_script_host_t* host,
                                             proscenia_vm_gc_handle_t handle) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || handle == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    impl->api.gchandle_free(static_cast<uintptr_t>(handle));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_resolve_handle(proscenia_script_host_t* host,
                                             proscenia_vm_gc_handle_t handle,
                                             proscenia_vm_object_t* out_obj) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_obj) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (handle == PROSCENIA_VM_HANDLE_NULL) {
        *out_obj = PROSCENIA_VM_HANDLE_NULL;
        return PROSCENIA_SCRIPT_OK;
    }
    Il2CppObject* o = impl->api.gchandle_get_target(static_cast<uintptr_t>(handle));
    *out_obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(o));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_invoke_method(proscenia_script_host_t* host,
                                            proscenia_vm_method_t method_h,
                                            proscenia_vm_object_t instance_or_null, uint32_t argc,
                                            const proscenia_value_t* argv,
                                            proscenia_value_t* out_result,
                                            proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || method_h == PROSCENIA_VM_HANDLE_NULL) {
        set_err(out_err, "invalid arguments to il2cpp invoke_method");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const auto* method = reinterpret_cast<const MethodInfo*>(static_cast<uintptr_t>(method_h));
    void* inst = reinterpret_cast<void*>(static_cast<uintptr_t>(instance_or_null));
    if (inst && impl->api.method_is_instance(method)) {
        Il2CppClass* decl = impl->api.method_get_class(method);
        if (decl && impl->api.class_is_valuetype(decl)) {
            inst = impl->api.object_unbox(static_cast<Il2CppObject*>(inst));
        }
    }

    const uint32_t expected_argc = impl->api.method_get_param_count(method);
    const uint32_t use_argc = std::min(argc, expected_argc);
    std::vector<void*> params(expected_argc, nullptr);
    struct ArgBox {
        union {
            int32_t b;
            int32_t i32;
            uint32_t u32;
            int64_t i64;
            uint64_t u64;
            float f32;
            double f64;
            void* ptr;
            proscenia_abi_vec2_t v2;
            proscenia_abi_vec3_t v3;
            proscenia_abi_vec4_t v4;
        };
    };
    std::vector<ArgBox> storage(expected_argc);
    for (uint32_t i = 0; i < use_argc; ++i) {
        const auto& a = argv[i];
        const Il2CppType* pt = impl->api.method_get_param(method, i);
        const bool byref = pt && impl->api.type_is_byref(pt);
        const int et = pt ? impl->api.type_get_type(pt) : kElemObject;
        if (byref) {
            params[i] = (a.kind == PROSCENIA_VAL_PTR) ? a.as.ptr : nullptr;
            continue;
        }
        switch (a.kind) {
            case PROSCENIA_VAL_BOOL:
                storage[i].b = a.as.b ? 1 : 0;
                params[i] = &storage[i].b;
                break;
            case PROSCENIA_VAL_I32:
                storage[i].i32 = a.as.i32;
                params[i] = &storage[i].i32;
                break;
            case PROSCENIA_VAL_U32:
                storage[i].u32 = a.as.u32;
                params[i] = &storage[i].u32;
                break;
            case PROSCENIA_VAL_I64:
                storage[i].i64 = a.as.i64;
                params[i] = &storage[i].i64;
                break;
            case PROSCENIA_VAL_U64:
                storage[i].u64 = a.as.u64;
                params[i] = &storage[i].u64;
                break;
            case PROSCENIA_VAL_F32:
                storage[i].f32 = a.as.f32;
                params[i] = &storage[i].f32;
                break;
            case PROSCENIA_VAL_F64:
                storage[i].f64 = a.as.f64;
                params[i] = &storage[i].f64;
                break;
            case PROSCENIA_VAL_PTR:
                if (et == kElemI || et == kElemU) {
                    storage[i].ptr = a.as.ptr;
                    params[i] = &storage[i].ptr;
                } else {
                    params[i] = a.as.ptr;
                }
                break;
            case PROSCENIA_VAL_OBJECT: {
                auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(a.as.obj));
                if (o && et == kElemValueType) {
                    params[i] = impl->api.object_unbox(o);
                } else {
                    params[i] = o;
                }
                break;
            }
            case PROSCENIA_VAL_UTF8_VIEW:
                params[i] = a.as.utf8.data
                                ? impl->api.string_new_len(a.as.utf8.data,
                                                           static_cast<uint32_t>(a.as.utf8.length))
                                : nullptr;
                break;
            case PROSCENIA_VAL_VEC2:
                storage[i].v2 = a.as.v2;
                params[i] = &storage[i].v2;
                break;
            case PROSCENIA_VAL_VEC3:
                storage[i].v3 = a.as.v3;
                params[i] = &storage[i].v3;
                break;
            case PROSCENIA_VAL_VEC4:
            case PROSCENIA_VAL_QUAT:
                storage[i].v4 = a.as.v4;
                params[i] = &storage[i].v4;
                break;
            default:
                params[i] = nullptr;
                break;
        }
    }

    ++impl->stats.method_invokes;
    Il2CppException* exc = nullptr;
    Il2CppObject* ret = impl->api.runtime_invoke(
        method, inst, expected_argc > 0u ? params.data() : nullptr, &exc);
    if (exc) {
        format_il2cpp_exception(impl, exc, "il2cpp runtime_invoke exception", out_err);
        return PROSCENIA_SCRIPT_ERR_EXCEPTION;
    }

    if (out_result) {
        out_result->kind = PROSCENIA_VAL_VOID;
        const Il2CppType* rt = impl->api.method_get_return_type(method);
        const int ret_et = rt ? impl->api.type_get_type(rt) : kElemVoid;
        if (ret_et == kElemVoid) {
            out_result->kind = PROSCENIA_VAL_VOID;
        } else if (!ret) {
            out_result->kind = PROSCENIA_VAL_OBJECT;
            out_result->as.obj = PROSCENIA_VM_HANDLE_NULL;
        } else if (ret_et == kElemBoolean) {
            out_result->kind = PROSCENIA_VAL_BOOL;
            out_result->as.b = (*static_cast<const uint8_t*>(impl->api.object_unbox(ret))) ? 1 : 0;
        } else if (ret_et == kElemI1) {
            out_result->kind = PROSCENIA_VAL_I32;
            out_result->as.i32 = *static_cast<const int8_t*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemU1) {
            out_result->kind = PROSCENIA_VAL_U32;
            out_result->as.u32 = *static_cast<const uint8_t*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemI2) {
            out_result->kind = PROSCENIA_VAL_I32;
            out_result->as.i32 = *static_cast<const int16_t*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemU2 || ret_et == kElemChar) {
            out_result->kind = PROSCENIA_VAL_I32;
            out_result->as.i32 = *static_cast<const uint16_t*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemI4) {
            out_result->kind = PROSCENIA_VAL_I32;
            out_result->as.i32 = *static_cast<const int32_t*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemU4) {
            out_result->kind = PROSCENIA_VAL_U32;
            out_result->as.u32 = *static_cast<const uint32_t*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemI8) {
            out_result->kind = PROSCENIA_VAL_I64;
            out_result->as.i64 = *static_cast<const int64_t*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemU8) {
            out_result->kind = PROSCENIA_VAL_U64;
            out_result->as.u64 = *static_cast<const uint64_t*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemR4) {
            out_result->kind = PROSCENIA_VAL_F32;
            out_result->as.f32 = *static_cast<const float*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemR8) {
            out_result->kind = PROSCENIA_VAL_F64;
            out_result->as.f64 = *static_cast<const double*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemI || ret_et == kElemU || ret_et == kElemPtr) {
            out_result->kind = PROSCENIA_VAL_PTR;
            out_result->as.ptr = *static_cast<void* const*>(impl->api.object_unbox(ret));
        } else if (ret_et == kElemValueType) {
            Il2CppClass* rk = impl->api.class_from_il2cpp_type(rt);
            void* raw = impl->api.object_unbox(ret);
            if (rk && impl->api.class_is_enum(rk)) {
                out_result->kind = PROSCENIA_VAL_I32;
                out_result->as.i32 = *static_cast<const int32_t*>(raw);
            } else if (rk) {
                const char* ns = impl->api.class_get_namespace(rk);
                const char* nm = impl->api.class_get_name(rk);
                if (ns && nm && std::strcmp(ns, "UnityEngine") == 0) {
                    if (std::strcmp(nm, "Vector2") == 0) {
                        out_result->kind = PROSCENIA_VAL_VEC2;
                        std::memcpy(&out_result->as.v2, raw, sizeof(out_result->as.v2));
                        return PROSCENIA_SCRIPT_OK;
                    }
                    if (std::strcmp(nm, "Vector3") == 0) {
                        out_result->kind = PROSCENIA_VAL_VEC3;
                        std::memcpy(&out_result->as.v3, raw, sizeof(out_result->as.v3));
                        return PROSCENIA_SCRIPT_OK;
                    }
                    if (std::strcmp(nm, "Vector4") == 0 || std::strcmp(nm, "Color") == 0 ||
                        std::strcmp(nm, "Rect") == 0) {
                        out_result->kind = PROSCENIA_VAL_VEC4;
                        std::memcpy(&out_result->as.v4, raw, sizeof(out_result->as.v4));
                        return PROSCENIA_SCRIPT_OK;
                    }
                    if (std::strcmp(nm, "Quaternion") == 0) {
                        out_result->kind = PROSCENIA_VAL_QUAT;
                        std::memcpy(&out_result->as.v4, raw, sizeof(out_result->as.v4));
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
                out_result->kind = PROSCENIA_VAL_OBJECT;
                out_result->as.obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(ret));
            } else {
                out_result->kind = PROSCENIA_VAL_OBJECT;
                out_result->as.obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(ret));
            }
        } else {
            out_result->kind = PROSCENIA_VAL_OBJECT;
            out_result->as.obj = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(ret));
        }
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_collect_garbage(proscenia_script_host_t* host, int32_t full) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    impl->api.gc_collect(full ? 2 : 0);
    ++impl->stats.gc_collections;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_get_stats(proscenia_script_host_t* host,
                                        proscenia_script_stats_t* out_stats) {
    auto* impl = get_impl(host);
    if (!impl || !out_stats) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (impl->api.gc_get_used_size) {
        impl->stats.managed_heap_bytes = static_cast<uint64_t>(impl->api.gc_get_used_size());
    }
    *out_stats = impl->stats;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_attach_thread(proscenia_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !impl->api.thread_attach || !impl->domain) {
        return PROSCENIA_SCRIPT_OK;
    }
    (void)impl->api.thread_attach(impl->domain);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_detach_thread(proscenia_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !impl->api.thread_detach || !impl->api.thread_current) {
        return PROSCENIA_SCRIPT_OK;
    }
    if (Il2CppThread* th = impl->api.thread_current()) {
        impl->api.thread_detach(th);
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_set_field_ptr(proscenia_script_host_t* host,
                                            proscenia_vm_object_t obj, const char* field_name_utf8,
                                            void* ptr_value) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    FieldInfo* f = find_field_recursive(impl, impl->api.object_get_class(o), field_name_utf8);
    if (!f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    impl->api.field_set_value(o, f, &ptr_value);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_get_field_ptr(proscenia_script_host_t* host,
                                            proscenia_vm_object_t obj, const char* field_name_utf8,
                                            void** out_ptr_value) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8 ||
        !out_ptr_value) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    FieldInfo* f = find_field_recursive(impl, impl->api.object_get_class(o), field_name_utf8);
    if (!f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    void* val = nullptr;
    impl->api.field_get_value(o, f, &val);
    *out_ptr_value = val;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_create_byte_array(proscenia_script_host_t* host, const uint8_t* data,
                                                size_t length, proscenia_vm_object_t* out_array,
                                                proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !impl->cls_byte || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp create_byte_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    Il2CppArray* arr = impl->api.array_new(impl->cls_byte, length);
    if (!arr) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    if (data && length > 0u) {
        auto* dst = reinterpret_cast<uint8_t*>(arr) + impl->api.array_object_header_size();
        std::memcpy(dst, data, length);
    }
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_create_object_from_type(proscenia_script_host_t* host,
                                                      proscenia_vm_object_t system_type_obj,
                                                      proscenia_vm_object_t* out_object,
                                                      proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || system_type_obj == PROSCENIA_VM_HANDLE_NULL || !out_object) {
        set_err(out_err, "invalid arguments to il2cpp create_object_from_type");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* rtype = reinterpret_cast<Il2CppReflectionType*>(static_cast<uintptr_t>(system_type_obj));
    Il2CppClass* klass = impl->api.class_from_system_type(rtype);
    if (!klass) {
        set_err(out_err, "il2cpp_class_from_system_type returned null");
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    Il2CppObject* obj = impl->api.object_new(klass);
    if (!obj) {
        set_err(out_err, "il2cpp_object_new returned null");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    if (impl->api.runtime_object_init_exception) {
        Il2CppException* exc = nullptr;
        impl->api.runtime_object_init_exception(obj, &exc);
        if (exc) {
            format_il2cpp_exception(impl, exc, "ctor exception in create_object_from_type", out_err);
            return PROSCENIA_SCRIPT_ERR_EXCEPTION;
        }
    }
    *out_object = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(obj));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_set_field_object(proscenia_script_host_t* host,
                                               proscenia_vm_object_t obj,
                                               const char* field_name_utf8,
                                               proscenia_vm_object_t value_obj) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    FieldInfo* f = find_field_recursive(impl, impl->api.object_get_class(o), field_name_utf8);
    if (!f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    auto* vo = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(value_obj));
    impl->api.field_set_value_object(o, f, vo);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_create_string_array(proscenia_script_host_t* host,
                                                  const proscenia_utf8_view_t* items, size_t count,
                                                  proscenia_vm_object_t* out_array,
                                                  proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !impl->cls_string || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp create_string_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    Il2CppArray* arr = impl->api.array_new(impl->cls_string, count);
    if (!arr) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    auto** slots = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(arr) +
                                            impl->api.array_object_header_size());
    for (size_t i = 0; i < count; ++i) {
        Il2CppString* s = (items && items[i].data)
                              ? impl->api.string_new_len(items[i].data,
                                                         static_cast<uint32_t>(items[i].length))
                              : impl->api.string_new_len("", 0u);
        if (impl->api.gc_wbarrier_set_field) {
            impl->api.gc_wbarrier_set_field(reinterpret_cast<Il2CppObject*>(arr), &slots[i], s);
        } else {
            slots[i] = s;
        }
    }
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_get_gc_handle_intptr(proscenia_script_host_t* host,
                                                   proscenia_vm_gc_handle_t handle,
                                                   void** out_intptr) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_intptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    *out_intptr = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_is_instance_of_type(proscenia_script_host_t* host,
                                                  proscenia_vm_object_t obj,
                                                  proscenia_vm_object_t system_type_obj,
                                                  int32_t* out_is_instance) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_is_instance) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    *out_is_instance = 0;
    if (obj == PROSCENIA_VM_HANDLE_NULL || system_type_obj == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_SCRIPT_OK;
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    auto* rtype = reinterpret_cast<Il2CppReflectionType*>(static_cast<uintptr_t>(system_type_obj));
    Il2CppClass* target_cls = impl->api.class_from_system_type(rtype);
    Il2CppClass* obj_cls = impl->api.object_get_class(o);
    if (target_cls && obj_cls && impl->api.class_is_assignable_from(target_cls, obj_cls)) {
        *out_is_instance = 1;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_get_object_class(proscenia_script_host_t* host,
                                               proscenia_vm_object_t obj,
                                               proscenia_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !out_class) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    Il2CppClass* k = impl->api.object_get_class(o);
    if (!k) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_class = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(k));
    return PROSCENIA_SCRIPT_OK;
}

bool is_unity_builtin_serializable_type(Il2CppImpl* impl, Il2CppClass* k) {
    if (!impl || !k) return false;
    const char* ns = impl->api.class_get_namespace(k);
    const char* nm = impl->api.class_get_name(k);
    if (!ns || !nm || std::strcmp(ns, "UnityEngine") != 0) return false;
    return std::strcmp(nm, "Vector2") == 0 || std::strcmp(nm, "Vector3") == 0 ||
           std::strcmp(nm, "Vector4") == 0 || std::strcmp(nm, "Quaternion") == 0 ||
           std::strcmp(nm, "Color") == 0 || std::strcmp(nm, "Color32") == 0 ||
           std::strcmp(nm, "Rect") == 0 || std::strcmp(nm, "RectInt") == 0 ||
           std::strcmp(nm, "RectOffset") == 0 || std::strcmp(nm, "Vector2Int") == 0 ||
           std::strcmp(nm, "Vector3Int") == 0 || std::strcmp(nm, "LayerMask") == 0 ||
           std::strcmp(nm, "Bounds") == 0 || std::strcmp(nm, "BoundsInt") == 0 ||
           std::strcmp(nm, "Matrix4x4") == 0 || std::strcmp(nm, "Hash128") == 0 ||
           std::strcmp(nm, "AnimationCurve") == 0 || std::strcmp(nm, "Gradient") == 0 ||
           std::strcmp(nm, "Keyframe") == 0 || std::strcmp(nm, "GradientColorKey") == 0 ||
           std::strcmp(nm, "GradientAlphaKey") == 0;
}

bool is_non_serializable_user_type(Il2CppImpl* impl, Il2CppClass* k) {
    if (!impl || !k) return true;
    if (impl->api.class_is_interface && impl->api.class_is_interface(k)) return true;
    // Unity does not serialize Delegate / MulticastDelegate fields.
    for (Il2CppClass* p = k; p; p = impl->api.class_get_parent(p)) {
        const char* pns = impl->api.class_get_namespace(p);
        const char* pnm = impl->api.class_get_name(p);
        if (pns && pnm && std::strcmp(pns, "System") == 0 &&
            (std::strcmp(pnm, "Delegate") == 0 || std::strcmp(pnm, "MulticastDelegate") == 0)) {
            return true;
        }
    }
    if (impl->cls_unity_object && impl->api.class_is_assignable_from(impl->cls_unity_object, k)) {
        return false;
    }
    if (is_unity_builtin_serializable_type(impl, k)) return false;
    const char* ns = impl->api.class_get_namespace(k);
    if (ns && (std::strcmp(ns, "System.Collections.Generic") == 0 ||
               std::strcmp(ns, "System.Collections") == 0)) {
        return true;
    }
    // ECMA-335 TypeAttributes.Serializable == 0x2000.
    if (impl->api.class_get_flags && ((impl->api.class_get_flags(k) & 0x2000) == 0)) {
        return true;
    }
    return false;
}

proscenia_field_kind_t map_il2cpp_field_type(Il2CppImpl* impl, const Il2CppType* ft,
                                             proscenia_field_kind_t& out_elem_kind,
                                             uint32_t& out_scalar_size,
                                             proscenia_vm_class_t& out_val_cls) {
    out_elem_kind = PROSCENIA_FIELD_UNSUPPORTED;
    out_scalar_size = 0u;
    out_val_cls = PROSCENIA_VM_HANDLE_NULL;
    if (!impl || !ft) return PROSCENIA_FIELD_UNSUPPORTED;

    const int et = impl->api.type_get_type(ft);
    switch (et) {
        case kElemBoolean: out_scalar_size = 1u; return PROSCENIA_FIELD_BOOL;
        case kElemI1: out_scalar_size = 1u; return PROSCENIA_FIELD_I8;
        case kElemU1: out_scalar_size = 1u; return PROSCENIA_FIELD_U8;
        case kElemI2: out_scalar_size = 2u; return PROSCENIA_FIELD_I16;
        case kElemU2: out_scalar_size = 2u; return PROSCENIA_FIELD_U16;
        case kElemChar: out_scalar_size = 2u; return PROSCENIA_FIELD_CHAR;
        case kElemI4: out_scalar_size = 4u; return PROSCENIA_FIELD_I32;
        case kElemU4: out_scalar_size = 4u; return PROSCENIA_FIELD_U32;
        case kElemI8: out_scalar_size = 8u; return PROSCENIA_FIELD_I64;
        case kElemU8: out_scalar_size = 8u; return PROSCENIA_FIELD_U64;
        case kElemR4: out_scalar_size = 4u; return PROSCENIA_FIELD_F32;
        case kElemR8: out_scalar_size = 8u; return PROSCENIA_FIELD_F64;
        case kElemString: return PROSCENIA_FIELD_STRING;
        case kElemValueType: {
            Il2CppClass* vk = impl->api.class_from_il2cpp_type(ft);
            if (!vk) return PROSCENIA_FIELD_UNSUPPORTED;
            if (impl->api.class_is_enum(vk)) {
                const Il2CppType* bt = impl->api.class_enum_basetype(vk);
                return bt ? map_il2cpp_field_type(impl, bt, out_elem_kind, out_scalar_size,
                                                  out_val_cls)
                          : PROSCENIA_FIELD_I32;
            }
            if (is_non_serializable_user_type(impl, vk)) return PROSCENIA_FIELD_UNSUPPORTED;
            uint32_t align = 0;
            const int32_t sz = impl->api.class_value_size(vk, &align);
            out_scalar_size = static_cast<uint32_t>(std::max(0, sz));
            out_val_cls = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(vk));
            return PROSCENIA_FIELD_SERIALIZABLE_VALUE;
        }
        case kElemClass: {
            Il2CppClass* ck = impl->api.class_from_il2cpp_type(ft);
            if (!ck) return PROSCENIA_FIELD_UNSUPPORTED;
            out_val_cls = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(ck));
            if (impl->cls_unity_object &&
                impl->api.class_is_assignable_from(impl->cls_unity_object, ck)) {
                return PROSCENIA_FIELD_UNITY_OBJECT;
            }
            if (is_non_serializable_user_type(impl, ck)) return PROSCENIA_FIELD_UNSUPPORTED;
            return PROSCENIA_FIELD_SERIALIZABLE_CLASS;
        }
        case kElemSzArray: {
            Il2CppClass* ak = impl->api.class_from_il2cpp_type(ft);
            Il2CppClass* ek = ak ? impl->api.class_get_element_class(ak) : nullptr;
            if (!ek) return PROSCENIA_FIELD_UNSUPPORTED;
            proscenia_field_kind_t dummy_e = PROSCENIA_FIELD_UNSUPPORTED;
            uint32_t dummy_sz = 0;
            proscenia_vm_class_t ek_cls = PROSCENIA_VM_HANDLE_NULL;
            out_elem_kind =
                map_il2cpp_field_type(impl, impl->api.class_get_type(ek), dummy_e, dummy_sz, ek_cls);
            if (out_elem_kind == PROSCENIA_FIELD_UNSUPPORTED) return PROSCENIA_FIELD_UNSUPPORTED;
            out_val_cls = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(ek));
            out_scalar_size = dummy_sz;
            return PROSCENIA_FIELD_ARRAY;
        }
        case kElemGenericInst: {
            Il2CppClass* gk = impl->api.class_from_il2cpp_type(ft);
            if (!gk) return PROSCENIA_FIELD_UNSUPPORTED;
            const char* ns = impl->api.class_get_namespace(gk);
            const char* nm = impl->api.class_get_name(gk);
            if (ns && nm && std::strcmp(ns, "System.Collections.Generic") == 0 &&
                std::strcmp(nm, "List`1") == 0) {
                if (FieldInfo* f_items = impl->api.class_get_field_from_name(gk, "_items")) {
                    const Il2CppType* it = impl->api.field_get_type(f_items);
                    Il2CppClass* ak = it ? impl->api.class_from_il2cpp_type(it) : nullptr;
                    Il2CppClass* ek = ak ? impl->api.class_get_element_class(ak) : nullptr;
                    if (ek) {
                        proscenia_field_kind_t dummy_e = PROSCENIA_FIELD_UNSUPPORTED;
                        uint32_t dummy_sz = 0;
                        proscenia_vm_class_t ek_cls = PROSCENIA_VM_HANDLE_NULL;
                        out_elem_kind = map_il2cpp_field_type(impl, impl->api.class_get_type(ek),
                                                              dummy_e, dummy_sz, ek_cls);
                        if (out_elem_kind == PROSCENIA_FIELD_UNSUPPORTED) {
                            return PROSCENIA_FIELD_UNSUPPORTED;
                        }
                        out_val_cls =
                            static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(ek));
                        out_scalar_size = dummy_sz;
                        return PROSCENIA_FIELD_LIST;
                    }
                }
                return PROSCENIA_FIELD_UNSUPPORTED;
            }
            if (is_non_serializable_user_type(impl, gk)) return PROSCENIA_FIELD_UNSUPPORTED;
            out_val_cls = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(gk));
            return impl->api.class_is_valuetype(gk) ? PROSCENIA_FIELD_SERIALIZABLE_VALUE
                                                    : PROSCENIA_FIELD_SERIALIZABLE_CLASS;
        }
        default:
            return PROSCENIA_FIELD_UNSUPPORTED;
    }
}

proscenia_script_status_t il2_get_serializable_fields(proscenia_script_host_t* host,
                                                      proscenia_vm_class_t klass_h,
                                                      proscenia_field_desc_t* out_fields,
                                                      size_t max_fields, size_t* out_count) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || klass_h == PROSCENIA_VM_HANDLE_NULL || !out_count) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* klass = reinterpret_cast<Il2CppClass*>(static_cast<uintptr_t>(klass_h));

    // Walk hierarchy base-to-derived, stopping before UnityEngine.Object / MonoBehaviour base fields.
    std::vector<Il2CppClass*> chain;
    for (Il2CppClass* c = klass; c; c = impl->api.class_get_parent(c)) {
        const char* ns = impl->api.class_get_namespace(c);
        const char* nm = impl->api.class_get_name(c);
        if (ns && nm && std::strcmp(ns, "System") == 0 &&
            (std::strcmp(nm, "Object") == 0 || std::strcmp(nm, "ValueType") == 0)) {
            break;
        }
        if (ns && nm && std::strcmp(ns, "UnityEngine") == 0 &&
            (std::strcmp(nm, "Object") == 0 || std::strcmp(nm, "Component") == 0 ||
             std::strcmp(nm, "Behaviour") == 0 || std::strcmp(nm, "MonoBehaviour") == 0 ||
             std::strcmp(nm, "ScriptableObject") == 0)) {
            break;
        }
        chain.push_back(c);
    }

    size_t count = 0;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        Il2CppClass* c = *it;
        const char* cns = impl->api.class_get_namespace(c);
        const char* cnm = impl->api.class_get_name(c);
        // Built-in Unity sequential structs serialize their private backing fields without
        // [SerializeField] (e.g. Rect, Vector2Int, LayerMask, Bounds).
        // UnityEngine.RectOffset is excluded so sub_need==0 triggers bridge_materialize's
        // 4-int32 RectOffset deserializer instead of exposing native m_Ptr/m_SourceStyle.
        const bool is_builtin_fields =
            cns && cnm && std::strcmp(cns, "UnityEngine") == 0 &&
            (std::strcmp(cnm, "Rect") == 0 || std::strcmp(cnm, "RectInt") == 0 ||
             std::strcmp(cnm, "Vector2Int") == 0 ||
             std::strcmp(cnm, "Vector3Int") == 0 || std::strcmp(cnm, "LayerMask") == 0 ||
             std::strcmp(cnm, "Bounds") == 0 || std::strcmp(cnm, "BoundsInt") == 0);
        void* iter = nullptr;
        while (FieldInfo* f = impl->api.class_get_fields(c, &iter)) {
            const int flags = impl->api.field_get_flags(f);
            // Skip static (0x10), literal (0x40), initonly (0x20), NonSerialized (0x80).
            if ((flags & (0x10 | 0x40 | 0x20 | 0x80)) != 0) continue;
            const bool is_public = ((flags & 0x07) == 0x06);
            const bool has_sf = impl->api.field_has_attribute && impl->cls_serialize_field &&
                                impl->api.field_has_attribute(f, impl->cls_serialize_field);
            const bool has_sr = impl->api.field_has_attribute && impl->cls_serialize_ref &&
                                impl->api.field_has_attribute(f, impl->cls_serialize_ref);
            if (!is_builtin_fields && !is_public && !has_sf && !has_sr) continue;

            proscenia_field_kind_t elem_kind = PROSCENIA_FIELD_UNSUPPORTED;
            uint32_t scalar_size = 0;
            proscenia_vm_class_t val_cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_field_kind_t kind = PROSCENIA_FIELD_UNSUPPORTED;
            const Il2CppType* ft = impl->api.field_get_type(f);
            if (has_sr && ft) {
                const int et = impl->api.type_get_type(ft);
                if (et == kElemSzArray) {
                    Il2CppClass* ak = impl->api.class_from_il2cpp_type(ft);
                    Il2CppClass* ek = ak ? impl->api.class_get_element_class(ak) : nullptr;
                    kind = PROSCENIA_FIELD_ARRAY;
                    elem_kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                    val_cls = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(ek));
                } else {
                    Il2CppClass* fk = impl->api.class_from_il2cpp_type(ft);
                    const char* fns = fk ? impl->api.class_get_namespace(fk) : nullptr;
                    const char* fnm = fk ? impl->api.class_get_name(fk) : nullptr;
                    if (fns && fnm && std::strcmp(fns, "System.Collections.Generic") == 0 &&
                        std::strcmp(fnm, "List`1") == 0) {
                        FieldInfo* fi = impl->api.class_get_field_from_name(fk, "_items");
                        const Il2CppType* it2 = fi ? impl->api.field_get_type(fi) : nullptr;
                        Il2CppClass* ak = it2 ? impl->api.class_from_il2cpp_type(it2) : nullptr;
                        Il2CppClass* ek = ak ? impl->api.class_get_element_class(ak) : nullptr;
                        kind = PROSCENIA_FIELD_LIST;
                        elem_kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                        val_cls = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(ek));
                    } else {
                        kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                        val_cls = static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(fk));
                    }
                }
            } else {
                kind = map_il2cpp_field_type(impl, ft, elem_kind, scalar_size, val_cls);
            }
            if (kind == PROSCENIA_FIELD_UNSUPPORTED) continue;

            uint32_t fid = 0;
            {
                std::lock_guard<std::mutex> lock(impl->mu);
                auto fit = impl->field_id_by_ptr.find(f);
                if (fit != impl->field_id_by_ptr.end()) {
                    fid = fit->second;
                } else {
                    impl->field_defs.push_back(f);
                    fid = static_cast<uint32_t>(impl->field_defs.size());
                    impl->field_id_by_ptr.emplace(f, fid);
                }
            }
            if (out_fields && count < max_fields) {
                out_fields[count] = proscenia_field_desc_t{
                    impl->api.field_get_name(f),
                    fid,
                    has_sr ? 1u : 0u,
                    kind,
                    elem_kind,
                    scalar_size,
                    val_cls,
                };
            }
            ++count;
        }
    }
    *out_count = count;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_set_field_data(proscenia_script_host_t* host,
                                             proscenia_vm_object_t obj, uint32_t field_id,
                                             proscenia_field_kind_t kind, const void* data_ptr,
                                             size_t data_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0u) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    FieldInfo* f = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl->mu);
        if (field_id > impl->field_defs.size()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        f = impl->field_defs[field_id - 1u];
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    if (!f || !o) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    auto write_ref_field = [&](Il2CppObject* target, FieldInfo* field, void* val) {
        auto** slot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(target) +
                                               impl->api.field_get_offset(field));
        if (impl->api.gc_wbarrier_set_field) {
            impl->api.gc_wbarrier_set_field(target, slot, val);
        } else {
            *slot = val;
        }
    };

    if (kind == PROSCENIA_FIELD_STRING) {
        Il2CppString* s = nullptr;
        if (data_ptr && data_size >= sizeof(proscenia_utf8_view_t)) {
            const auto* uv = static_cast<const proscenia_utf8_view_t*>(data_ptr);
            s = uv->data ? impl->api.string_new_len(uv->data, static_cast<uint32_t>(uv->length))
                         : impl->api.string_new_len("", 0u);
        } else {
            s = impl->api.string_new_len("", 0u);
        }
        write_ref_field(o, f, s);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_UNITY_OBJECT || kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
        proscenia_vm_object_t vo_h = PROSCENIA_VM_HANDLE_NULL;
        if (data_ptr && data_size >= sizeof(vo_h)) {
            std::memcpy(&vo_h, data_ptr, sizeof(vo_h));
        }
        auto* vo = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(vo_h));
        write_ref_field(o, f, vo);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
        proscenia_vm_object_t boxed_h = PROSCENIA_VM_HANDLE_NULL;
        if (data_ptr && data_size >= sizeof(boxed_h)) {
            std::memcpy(&boxed_h, data_ptr, sizeof(boxed_h));
        }
        if (boxed_h != PROSCENIA_VM_HANDLE_NULL) {
            auto* boxed = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(boxed_h));
            impl->api.field_set_value(o, f, impl->api.object_unbox(boxed));
        }
        return PROSCENIA_SCRIPT_OK;
    }
    if (data_ptr && data_size > 0u) {
        impl->api.field_set_value(o, f, const_cast<void*>(data_ptr));
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_set_field_list_or_array(
    proscenia_script_host_t* host, proscenia_vm_object_t obj, uint32_t field_id,
    proscenia_field_kind_t container_kind, proscenia_vm_class_t elem_class_h,
    proscenia_field_kind_t elem_kind, const proscenia_value_t* elements, size_t element_count) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0u) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    FieldInfo* f = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl->mu);
        if (field_id > impl->field_defs.size()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        f = impl->field_defs[field_id - 1u];
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    if (!f || !o) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    Il2CppClass* elem_klass = reinterpret_cast<Il2CppClass*>(static_cast<uintptr_t>(elem_class_h));
    if (!elem_klass) {
        switch (elem_kind) {
            case PROSCENIA_FIELD_BOOL: elem_klass = impl->cls_boolean; break;
            case PROSCENIA_FIELD_I8: elem_klass = impl->cls_sbyte; break;
            case PROSCENIA_FIELD_U8: elem_klass = impl->cls_byte; break;
            case PROSCENIA_FIELD_I16: elem_klass = impl->cls_int16; break;
            case PROSCENIA_FIELD_U16: elem_klass = impl->cls_uint16; break;
            case PROSCENIA_FIELD_CHAR: elem_klass = impl->cls_char; break;
            case PROSCENIA_FIELD_I32: elem_klass = impl->cls_int32; break;
            case PROSCENIA_FIELD_U32: elem_klass = impl->cls_uint32; break;
            case PROSCENIA_FIELD_I64: elem_klass = impl->cls_int64; break;
            case PROSCENIA_FIELD_U64: elem_klass = impl->cls_uint64; break;
            case PROSCENIA_FIELD_F32: elem_klass = impl->cls_single; break;
            case PROSCENIA_FIELD_F64: elem_klass = impl->cls_double; break;
            case PROSCENIA_FIELD_STRING: elem_klass = impl->cls_string; break;
            default: elem_klass = impl->cls_object; break;
        }
    }
    if (!elem_klass) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    Il2CppArray* arr = impl->api.array_new(elem_klass, element_count);
    if (!arr) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    const size_t elem_size = static_cast<size_t>(
        std::max(1, impl->api.array_element_size(impl->api.object_get_class(
                        reinterpret_cast<Il2CppObject*>(arr)))));
    auto* base = reinterpret_cast<uint8_t*>(arr) + impl->api.array_object_header_size();

    for (size_t i = 0; i < element_count; ++i) {
        const auto& v = elements[i];
        uint8_t* dst = base + i * elem_size;
        if (elem_kind == PROSCENIA_FIELD_STRING) {
            Il2CppString* s = (v.kind == PROSCENIA_VAL_UTF8_VIEW && v.as.utf8.data)
                                  ? impl->api.string_new_len(v.as.utf8.data,
                                                             static_cast<uint32_t>(v.as.utf8.length))
                                  : impl->api.string_new_len("", 0u);
            if (impl->api.gc_wbarrier_set_field) {
                impl->api.gc_wbarrier_set_field(reinterpret_cast<Il2CppObject*>(arr),
                                                reinterpret_cast<void**>(dst), s);
            } else {
                std::memcpy(dst, &s, sizeof(s));
            }
        } else if (elem_kind == PROSCENIA_FIELD_UNITY_OBJECT ||
                   elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
            void* p = (v.kind == PROSCENIA_VAL_OBJECT)
                          ? reinterpret_cast<void*>(static_cast<uintptr_t>(v.as.obj))
                          : nullptr;
            if (impl->api.gc_wbarrier_set_field) {
                impl->api.gc_wbarrier_set_field(reinterpret_cast<Il2CppObject*>(arr),
                                                reinterpret_cast<void**>(dst), p);
            } else {
                std::memcpy(dst, &p, sizeof(p));
            }
        } else if (elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
            if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                auto* boxed = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(v.as.obj));
                std::memcpy(dst, impl->api.object_unbox(boxed), elem_size);
            }
        } else {
            uint64_t raw = v.as.u64;
            std::memcpy(dst, &raw, std::min(elem_size, sizeof(raw)));
        }
    }

    if (container_kind == PROSCENIA_FIELD_ARRAY) {
        impl->api.field_set_value_object(o, f, reinterpret_cast<Il2CppObject*>(arr));
        return PROSCENIA_SCRIPT_OK;
    }

    Il2CppClass* list_cls = impl->api.class_from_il2cpp_type(impl->api.field_get_type(f));
    if (!list_cls) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    Il2CppObject* list_obj = impl->api.object_new(list_cls);
    if (!list_obj) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    if (FieldInfo* fi = impl->api.class_get_field_from_name(list_cls, "_items")) {
        impl->api.field_set_value_object(list_obj, fi, reinterpret_cast<Il2CppObject*>(arr));
    }
    if (FieldInfo* fs = impl->api.class_get_field_from_name(list_cls, "_size")) {
        int32_t sz = static_cast<int32_t>(element_count);
        impl->api.field_set_value(list_obj, fs, &sz);
    }
    if (FieldInfo* fv = impl->api.class_get_field_from_name(list_cls, "_version")) {
        int32_t ver = 0;
        impl->api.field_set_value(list_obj, fv, &ver);
    }
    impl->api.field_set_value_object(o, f, list_obj);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_create_object_array(proscenia_script_host_t* host,
                                                  proscenia_vm_class_t elem_class_h,
                                                  const proscenia_vm_object_t* items, size_t count,
                                                  proscenia_vm_object_t* out_array,
                                                  proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp create_object_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    Il2CppClass* ek = (elem_class_h != PROSCENIA_VM_HANDLE_NULL)
                          ? reinterpret_cast<Il2CppClass*>(static_cast<uintptr_t>(elem_class_h))
                          : impl->cls_object;
    if (!ek) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    Il2CppArray* arr = impl->api.array_new(ek, count);
    if (!arr) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    if (items && count > 0u) {
        auto** slots = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(arr) +
                                                impl->api.array_object_header_size());
        for (size_t i = 0; i < count; ++i) {
            void* p = (items[i] != PROSCENIA_VM_HANDLE_NULL)
                          ? reinterpret_cast<void*>(static_cast<uintptr_t>(items[i]))
                          : nullptr;
            if (impl->api.gc_wbarrier_set_field) {
                impl->api.gc_wbarrier_set_field(reinterpret_cast<Il2CppObject*>(arr), &slots[i], p);
            } else {
                slots[i] = p;
            }
        }
    }
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_create_object_array_from_type(
    proscenia_script_host_t* host, proscenia_vm_object_t system_type_obj,
    const proscenia_vm_object_t* items, size_t count, proscenia_vm_object_t* out_array,
    proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp create_object_array_from_type");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    Il2CppClass* ek = impl->cls_object;
    if (system_type_obj != PROSCENIA_VM_HANDLE_NULL) {
        auto* rtype =
            reinterpret_cast<Il2CppReflectionType*>(static_cast<uintptr_t>(system_type_obj));
        if (Il2CppClass* c = impl->api.class_from_system_type(rtype)) {
            ek = c;
        }
    }
    return il2_create_object_array(
        host, static_cast<proscenia_vm_class_t>(reinterpret_cast<uintptr_t>(ek)), items, count,
        out_array, out_err);
}

proscenia_script_status_t il2_get_field_bytes(proscenia_script_host_t* host,
                                              proscenia_vm_object_t obj,
                                              const char* field_name_utf8, void* out_buf,
                                              size_t buf_size, size_t* out_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8 ||
        !out_buf) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    FieldInfo* f = find_field_recursive(impl, impl->api.object_get_class(o), field_name_utf8);
    if (!f) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;

    const Il2CppType* ft = impl->api.field_get_type(f);
    size_t sz = sizeof(void*);
    if (ft) {
        const int et = impl->api.type_get_type(ft);
        switch (et) {
            case kElemBoolean:
            case kElemI1:
            case kElemU1: sz = 1u; break;
            case kElemI2:
            case kElemU2:
            case kElemChar: sz = 2u; break;
            case kElemI4:
            case kElemU4:
            case kElemR4: sz = 4u; break;
            case kElemI8:
            case kElemU8:
            case kElemR8: sz = 8u; break;
            case kElemValueType: {
                Il2CppClass* vk = impl->api.class_from_il2cpp_type(ft);
                uint32_t align = 0;
                const int32_t vsz = vk ? impl->api.class_value_size(vk, &align) : 0;
                if (vsz > 0) sz = static_cast<size_t>(vsz);
                break;
            }
            default: break;
        }
    }
    if (buf_size < sz) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    const size_t off = impl->api.field_get_offset(f);
    std::memcpy(out_buf, reinterpret_cast<const uint8_t*>(o) + off, sz);
    if (out_size) *out_size = sz;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_get_array_data(proscenia_script_host_t* host,
                                             proscenia_vm_object_t array_obj,
                                             const void** out_data, size_t* out_length,
                                             size_t* out_elem_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || array_obj == PROSCENIA_VM_HANDLE_NULL || !out_data ||
        !out_length || !out_elem_size) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* arr = reinterpret_cast<Il2CppArray*>(static_cast<uintptr_t>(array_obj));
    *out_length = static_cast<size_t>(impl->api.array_length(arr));
    *out_elem_size = static_cast<size_t>(
        std::max(0, impl->api.array_element_size(impl->api.object_get_class(
                        reinterpret_cast<Il2CppObject*>(arr)))));
    *out_data = reinterpret_cast<const uint8_t*>(arr) + impl->api.array_object_header_size();
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_create_string(proscenia_script_host_t* host,
                                            proscenia_utf8_view_t utf8,
                                            proscenia_vm_object_t* out_string,
                                            proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_string) {
        set_err(out_err, "invalid arguments to il2cpp create_string");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    Il2CppString* s = utf8.data
                          ? impl->api.string_new_len(utf8.data, static_cast<uint32_t>(utf8.length))
                          : impl->api.string_new_len("", 0u);
    if (!s) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    *out_string = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(s));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_create_float_array(proscenia_script_host_t* host, size_t length,
                                                 proscenia_vm_object_t* out_array,
                                                 proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !impl->cls_single || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp create_float_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    Il2CppArray* arr = impl->api.array_new(impl->cls_single, length);
    if (!arr) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    *out_array = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(arr));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_write_array_data(proscenia_script_host_t* host,
                                               proscenia_vm_object_t array_obj,
                                               size_t element_offset, const void* src_data,
                                               size_t byte_length) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || array_obj == PROSCENIA_VM_HANDLE_NULL || !src_data) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* arr = reinterpret_cast<Il2CppArray*>(static_cast<uintptr_t>(array_obj));
    const size_t len = static_cast<size_t>(impl->api.array_length(arr));
    const size_t esz = static_cast<size_t>(
        std::max(0, impl->api.array_element_size(impl->api.object_get_class(
                        reinterpret_cast<Il2CppObject*>(arr)))));
    if (element_offset > len || byte_length > (len - element_offset) * esz) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* dst = reinterpret_cast<uint8_t*>(arr) + impl->api.array_object_header_size() +
                element_offset * esz;
    std::memcpy(dst, src_data, byte_length);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_get_field_data(proscenia_script_host_t* host,
                                             proscenia_vm_object_t obj, uint32_t field_id,
                                             proscenia_field_kind_t kind, void* out_buf,
                                             size_t buf_size, size_t* out_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0u ||
        !out_buf) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    FieldInfo* f = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl->mu);
        if (field_id > impl->field_defs.size()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        f = impl->field_defs[field_id - 1u];
    }
    auto* o = reinterpret_cast<Il2CppObject*>(static_cast<uintptr_t>(obj));
    if (!f || !o) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    const size_t off = impl->api.field_get_offset(f);
    if (kind == PROSCENIA_FIELD_STRING || kind == PROSCENIA_FIELD_UNITY_OBJECT ||
        kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS || kind == PROSCENIA_FIELD_ARRAY ||
        kind == PROSCENIA_FIELD_LIST) {
        if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
        void* val = nullptr;
        impl->api.field_get_value(o, f, &val);
        const proscenia_vm_object_t hval =
            static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(val));
        std::memcpy(out_buf, &hval, sizeof(hval));
        if (out_size) *out_size = sizeof(hval);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
        if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
        const Il2CppType* ft = impl->api.field_get_type(f);
        Il2CppClass* vk = ft ? impl->api.class_from_il2cpp_type(ft) : nullptr;
        if (!vk) return PROSCENIA_SCRIPT_ERR_INTERNAL;
        Il2CppObject* boxed = impl->api.value_box(vk, reinterpret_cast<uint8_t*>(o) + off);
        const proscenia_vm_object_t hval =
            static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(boxed));
        std::memcpy(out_buf, &hval, sizeof(hval));
        if (out_size) *out_size = sizeof(hval);
        return PROSCENIA_SCRIPT_OK;
    }
    size_t sz = 4u;
    switch (kind) {
        case PROSCENIA_FIELD_BOOL:
        case PROSCENIA_FIELD_I8:
        case PROSCENIA_FIELD_U8: sz = 1u; break;
        case PROSCENIA_FIELD_I16:
        case PROSCENIA_FIELD_U16:
        case PROSCENIA_FIELD_CHAR: sz = 2u; break;
        case PROSCENIA_FIELD_I32:
        case PROSCENIA_FIELD_U32:
        case PROSCENIA_FIELD_F32: sz = 4u; break;
        case PROSCENIA_FIELD_I64:
        case PROSCENIA_FIELD_U64:
        case PROSCENIA_FIELD_F64: sz = 8u; break;
        default: {
            const Il2CppType* ft = impl->api.field_get_type(f);
            if (ft && impl->api.type_get_type(ft) == kElemValueType) {
                Il2CppClass* vk = impl->api.class_from_il2cpp_type(ft);
                uint32_t align = 0;
                const int32_t vsz = vk ? impl->api.class_value_size(vk, &align) : 0;
                if (vsz > 0) sz = static_cast<size_t>(vsz);
            }
            break;
        }
    }
    if (buf_size < sz) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    std::memcpy(out_buf, reinterpret_cast<const uint8_t*>(o) + off, sz);
    if (out_size) *out_size = sz;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_read_string_utf8(proscenia_script_host_t* host,
                                               proscenia_vm_object_t string_obj, char* out_buf,
                                               size_t buf_size, size_t* out_len) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_len) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (string_obj == PROSCENIA_VM_HANDLE_NULL) {
        *out_len = 0u;
        return PROSCENIA_SCRIPT_OK;
    }
    auto* s = reinterpret_cast<Il2CppString*>(static_cast<uintptr_t>(string_obj));
    const std::string utf8 =
        utf16_to_utf8(impl->api.string_chars(s), impl->api.string_length(s));
    *out_len = utf8.size();
    if (out_buf && buf_size > 0u && !utf8.empty()) {
        std::memcpy(out_buf, utf8.data(), std::min(buf_size, utf8.size()));
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2_box_value_bytes(proscenia_script_host_t* host,
                                              proscenia_vm_class_t value_class,
                                              const void* data_ptr, size_t data_size,
                                              proscenia_vm_object_t* out_object) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || value_class == PROSCENIA_VM_HANDLE_NULL || !data_ptr ||
        data_size == 0u || !out_object) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* vk = reinterpret_cast<Il2CppClass*>(static_cast<uintptr_t>(value_class));
    Il2CppObject* boxed = impl->api.value_box(vk, const_cast<void*>(data_ptr));
    if (!boxed) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    *out_object = static_cast<proscenia_vm_object_t>(reinterpret_cast<uintptr_t>(boxed));
    return PROSCENIA_SCRIPT_OK;
}

const uint32_t kIl2CppCaps = PROSCENIA_SCRIPT_CAP_NO_JIT | PROSCENIA_SCRIPT_CAP_MULTITHREAD |
                             PROSCENIA_SCRIPT_CAP_REFLECTION | PROSCENIA_SCRIPT_CAP_PINVOKE |
                             PROSCENIA_SCRIPT_CAP_GC_HANDLES;

const proscenia_script_host_vtable_t kIl2CppVtable = {
    static_cast<uint32_t>(sizeof(proscenia_script_host_vtable_t)),
    PROSCENIA_SCRIPT_ABI_VERSION,
    "il2cpp-native-aot",
    kIl2CppCaps,
    il2_destroy,
    il2_init,
    il2_shutdown,
    il2_register_icall,
    il2_invoke_icall,
    il2_load_assembly_bytes,
    il2_load_assembly_file,
    il2_find_class,
    il2_find_method,
    il2_create_object,
    il2_retain_handle,
    il2_release_handle,
    il2_resolve_handle,
    il2_invoke_method,
    il2_collect_garbage,
    il2_get_stats,
    il2_attach_thread,
    il2_detach_thread,
    il2_set_field_ptr,
    il2_get_field_ptr,
    il2_create_byte_array,
    il2_create_object_from_type,
    il2_set_field_object,
    il2_create_string_array,
    il2_get_gc_handle_intptr,
    il2_is_instance_of_type,
    il2_get_object_class,
    il2_get_serializable_fields,
    il2_set_field_data,
    il2_set_field_list_or_array,
    il2_create_object_array,
    il2_create_object_array_from_type,
    il2_get_field_bytes,
    il2_get_array_data,
    il2_create_string,
    il2_create_float_array,
    il2_write_array_data,
    il2_get_field_data,
    il2_read_string_utf8,
    il2_box_value_bytes,
};

proscenia_script_status_t il2_create_host(proscenia_script_host_t** out_host,
                                          proscenia_error_buf_t* out_err) {
    if (!out_host) {
        set_err(out_err, "out_host is null");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* impl = new (std::nothrow) Il2CppImpl();
    auto* host = new (std::nothrow) proscenia_script_host_t{&kIl2CppVtable, impl};
    if (!impl || !host) {
        delete impl;
        delete host;
        set_err(out_err, "out of memory creating IL2CPP host");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_host = host;
    return PROSCENIA_SCRIPT_OK;
}

const proscenia_script_backend_descriptor_t kIl2CppDescriptor = {
    static_cast<uint32_t>(sizeof(proscenia_script_backend_descriptor_t)),
    PROSCENIA_SCRIPT_ABI_VERSION,
    "il2cpp-native-aot",
    kIl2CppCaps,
    il2_create_host,
};

} // namespace

extern "C" const proscenia_script_backend_descriptor_t* proscenia_il2cpp_backend_descriptor(void) {
    return &kIl2CppDescriptor;
}
