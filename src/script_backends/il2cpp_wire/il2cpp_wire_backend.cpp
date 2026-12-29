#include "il2cpp_wire_backend.h"

#include "../common/wire_dllhost_c_abi.h"
#include "il2cpp_wire_marshal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace {

namespace fs = std::filesystem;
using namespace proscenia::il2cpp_wire;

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

// Default instruction budgets for Win64 IL2CPP interpretation (overridable via env vars).
// Heavy multi-bundle scene preloads (e.g. 13 layered character prefabs + voice banks in one
// PlayerLoop tick) can exceed 2B x64 instructions, so give steady calls 10B headroom.
constexpr uint64_t kDefaultInitBudget = 500000000ULL;
constexpr uint64_t kDefaultCallBudget = 10000000000ULL;

std::mutex g_lib_override_mu;
std::string g_lib_path_override;

uint64_t read_budget_env(const char* name, uint64_t fallback) {
    const char* v = std::getenv(name);
    if (!v || !v[0]) return fallback;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(v, &end, 10);
    return (end && end != v && parsed > 0ULL) ? static_cast<uint64_t>(parsed) : fallback;
}

void set_err(proscenia_error_buf_t* out_err, std::string_view msg) noexcept {
    if (!out_err || !out_err->data || out_err->capacity == 0u) return;
    const size_t n = std::min(msg.size(), out_err->capacity - 1u);
    std::memcpy(out_err->data, msg.data(), n);
    out_err->data[n] = '\0';
}

bool equals_ci(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

template <typename Fn>
bool load_dl_sym(void* lib, const char* name, Fn& out) {
#if !defined(_WIN32)
    void* raw = ::dlsym(lib, name);
    std::memcpy(&out, &raw, sizeof(out));
    return out != nullptr;
#else
    (void)lib;
    (void)name;
    out = nullptr;
    return false;
#endif
}

struct Il2CppGuestExports {
    uint64_t init = 0;
    uint64_t shutdown = 0;
    uint64_t set_data_dir = 0;
    uint64_t set_config_dir = 0;
    uint64_t set_temp_dir = 0;
    uint64_t set_commandline_arguments = 0;
    uint64_t register_log_callback = 0;
    uint64_t set_find_plugin_callback = 0;

    uint64_t add_internal_call = 0;
    uint64_t resolve_icall = 0;

    uint64_t domain_get = 0;
    uint64_t domain_get_assemblies = 0;
    uint64_t assembly_get_image = 0;
    uint64_t get_corlib = 0;
    uint64_t image_get_name = 0;

    uint64_t class_from_name = 0;
    uint64_t class_from_il2cpp_type = 0;
    uint64_t class_from_system_type = 0;
    uint64_t class_get_nested_types = 0;
    uint64_t class_get_methods = 0;
    uint64_t class_get_method_from_name = 0;
    uint64_t class_get_fields = 0;
    uint64_t class_get_field_from_name = 0;
    uint64_t class_get_parent = 0;
    uint64_t class_get_name = 0;
    uint64_t class_get_namespace = 0;
    uint64_t class_is_valuetype = 0;
    uint64_t class_is_enum = 0;
    uint64_t class_is_interface = 0;
    uint64_t class_get_flags = 0;
    uint64_t class_is_assignable_from = 0;
    uint64_t class_enum_basetype = 0;
    uint64_t class_get_element_class = 0;
    uint64_t class_instance_size = 0;
    uint64_t class_value_size = 0;
    uint64_t class_get_type = 0;
    uint64_t runtime_class_init = 0;

    uint64_t method_get_name = 0;
    uint64_t method_get_param_count = 0;
    uint64_t method_get_param = 0;
    uint64_t method_get_return_type = 0;
    uint64_t method_is_instance = 0;
    uint64_t method_get_flags = 0;
    uint64_t method_get_class = 0;

    uint64_t field_get_name = 0;
    uint64_t field_get_flags = 0;
    uint64_t field_get_offset = 0;
    uint64_t field_get_type = 0;
    uint64_t field_get_value = 0;
    uint64_t field_set_value = 0;
    uint64_t field_set_value_object = 0;
    uint64_t field_has_attribute = 0;

    uint64_t type_get_type = 0;
    uint64_t type_is_byref = 0;
    uint64_t type_get_class_or_element_class = 0;
    uint64_t type_get_name = 0;
    uint64_t type_get_object = 0;

    uint64_t object_new = 0;
    uint64_t object_get_class = 0;
    uint64_t object_unbox = 0;
    uint64_t value_box = 0;
    uint64_t object_header_size = 0;
    uint64_t array_object_header_size = 0;

    uint64_t runtime_invoke = 0;
    uint64_t runtime_object_init_exception = 0;

    uint64_t string_new_len = 0;
    uint64_t string_chars = 0;
    uint64_t string_length = 0;

    uint64_t array_new = 0;
    uint64_t array_length = 0;
    uint64_t array_element_size = 0;

    uint64_t gchandle_new = 0;
    uint64_t gchandle_new_weakref = 0;
    uint64_t gchandle_get_target = 0;
    uint64_t gchandle_free = 0;
    uint64_t gc_collect = 0;
    uint64_t gc_wbarrier_set_field = 0;
    uint64_t gc_get_used_size = 0;
    uint64_t gc_alloc_fixed = 0;
    uint64_t gc_free_fixed = 0;

    uint64_t format_exception = 0;
    uint64_t format_stack_trace = 0;
    uint64_t raise_exception = 0;
    uint64_t exception_from_name_msg = 0;

    uint64_t thread_attach = 0;
    uint64_t thread_detach = 0;
    uint64_t thread_current = 0;
    uint64_t free_mem = 0;
};

struct Il2CppWireImpl;

struct RegisteredIcallEntry {
    proscenia_icall_fn fn = nullptr;
    void* user_data = nullptr;
};

enum class IcallSpecialKind : uint8_t {
    None = 0,
    BindingsAllocatorFree,
    BurstGetOrCreateSharedMemory,
    UnsafeMalloc,
    UnsafeFree,
    UnsafeMemClear,
    UnsafeMemSet,
    UnsafeMemCpy,
    UnsafeMemMove,
    UnsafeMemCmp,
    MeshSetVertexBufferData,
    MeshSetIndexBufferData,
    GetComponentFastPath,
    JobsSchedule,
    AppGuestPath,
    CreateJobReflectionData,
};

struct IcallTrampolineSlot {
    proscenia_script_host_t* host = nullptr;
    Il2CppWireImpl* impl = nullptr;
    proscenia_icall_fn fn = nullptr;
    void* user_data = nullptr;
    std::string signature;
    std::vector<Win64ParamPlan> params;
    Win64RetKind ret_kind = Win64RetKind::Gp;
    IcallSpecialKind special = IcallSpecialKind::None;
    bool is_fast_reg_only = false;
    uint64_t guest_stub_addr = 0u;
    uint64_t guest_name_addr = 0u;
};

struct Il2CppWireImpl {
    void* wire_dl = nullptr;
    proscenia_wire_dllhost_api_t wire{};
    WireDllHost* wh = nullptr;
    Il2CppGuestExports exp{};

    bool initialized = false;
    bool owns_il2cpp_lifetime = false;
    uint64_t domain_addr = 0u;
    uint64_t init_budget = kDefaultInitBudget;
    uint64_t call_budget = kDefaultCallBudget;

    fs::path game_root_dir;
    std::string game_data_dir;
    std::string plugins_dir;
    void (*log_fn)(int32_t level, const char* utf8_msg, void* user_data) = nullptr;
    void* log_user_data = nullptr;

    uint32_t cached_obj_hdr_size = 0u;
    uint32_t cached_arr_hdr_size = 0u;

    // Guest-side GC root ring (GC_MALLOC_UNCOLLECTABLE via il2cpp_gc_alloc_fixed or pinned
    // object[] fallback). Host C++ stack frames live outside the Win64 guest stack, so any
    // newly allocated/returned Il2CppObject* held across subsequent guest allocations (e.g.
    // JsonUtility or MonoBehaviour deserialization) must be visible to guest Boehm GC.
    static constexpr uint32_t kRootRingSize = 16384u;
    uint64_t root_ring_obj = 0u;
    uint64_t root_ring_data = 0u;
    uint64_t root_ring_gchandle = 0u;
    bool root_ring_is_fixed = false;
    uint32_t root_ring_cursor = 0u;

    proscenia_script_stats_t stats{};
    std::unordered_map<std::string, uint64_t> images_by_name;
    std::vector<uint64_t> all_images;

    std::unordered_map<std::string, RegisteredIcallEntry> icalls;
    struct MethodCacheKey {
        uint64_t klass = 0;
        std::string name;
        uint32_t param_count = 0;
        bool operator==(const MethodCacheKey& o) const noexcept {
            return klass == o.klass && param_count == o.param_count && name == o.name;
        }
    };
    struct MethodCacheHash {
        size_t operator()(const MethodCacheKey& k) const noexcept {
            size_t h = std::hash<uint64_t>{}(k.klass);
            h ^= std::hash<std::string>{}(k.name) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= std::hash<uint32_t>{}(k.param_count) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    std::unordered_map<MethodCacheKey, uint64_t, MethodCacheHash> method_cache;
    std::vector<std::unique_ptr<IcallTrampolineSlot>> trampolines;
    uint64_t log_cb_guest_addr = 0u;
    uint64_t plugin_cb_guest_addr = 0u;
    std::unordered_map<std::string, uint64_t> plugin_guest_wstr_cache;

    // Field registry (1-based field_id -> guest FieldInfo* + stable host string).
    std::vector<uint64_t> field_defs;
    std::vector<std::unique_ptr<std::string>> field_names;
    std::unordered_map<uint64_t, uint32_t> field_id_by_addr;

    // Immutable metadata caches to reduce interpreter round-trips.
    std::unordered_map<uint64_t, std::string> class_name_cache;
    std::unordered_map<uint64_t, std::string> class_ns_cache;
    std::unordered_map<uint64_t, uint64_t> class_parent_cache;
    std::unordered_map<std::string, uint64_t> class_lookup_cache;
    std::unordered_map<std::string, uint64_t> image_class_cache;
    std::unordered_map<uint64_t, bool> class_is_valuetype_cache;
    std::unordered_map<uint64_t, bool> class_is_enum_cache;
    std::unordered_map<uint64_t, bool> class_is_interface_cache;
    std::unordered_map<uint64_t, int32_t> class_value_size_cache;
    std::unordered_map<uint64_t, int32_t> array_elem_size_cache;
    std::unordered_map<uint64_t, uint64_t> system_type_class_cache;
    // Strong GC handles pinning cached Il2CppReflectionType* keys so Boehm GC cannot
    // reclaim and reuse an address for a different System.Type (which would cause stale
    // class hits and InvalidCastException in JsonUtility.FromJsonInternal / GetComponent).
    std::vector<uint64_t> pinned_system_type_handles;
    struct ClassPairKey {
        uint64_t a = 0u;
        uint64_t b = 0u;
        bool operator==(const ClassPairKey& o) const noexcept { return a == o.a && b == o.b; }
    };
    struct ClassPairHash {
        size_t operator()(const ClassPairKey& k) const noexcept {
            size_t h = std::hash<uint64_t>{}(k.a);
            h ^= std::hash<uint64_t>{}(k.b) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    std::unordered_map<ClassPairKey, bool, ClassPairHash> class_assignable_cache;
    struct FieldLookupKey {
        uint64_t klass = 0u;
        std::string name;
        bool operator==(const FieldLookupKey& o) const noexcept {
            return klass == o.klass && name == o.name;
        }
    };
    struct FieldLookupHash {
        size_t operator()(const FieldLookupKey& k) const noexcept {
            size_t h = std::hash<uint64_t>{}(k.klass);
            h ^= std::hash<std::string>{}(k.name) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    std::unordered_map<FieldLookupKey, uint64_t, FieldLookupHash> field_lookup_cache;
    std::unordered_map<uint64_t, uint64_t> field_offset_cache;
    struct CachedFieldInfo {
        uint64_t offset = 0u;
        size_t byte_size = 8u;
        bool is_static = false;
    };
    std::unordered_map<uint64_t, CachedFieldInfo> field_info_cache;
    std::unordered_map<uint64_t, std::vector<proscenia_field_desc_t>> serializable_fields_cache;

    enum class RetUnityKind : uint8_t { None, Vec2, Vec3, Vec4, Quat };
    enum class FastMethodKind : uint8_t { None, ListRefAdd, ListRefClear };
    struct MethodParamMeta {
        bool byref = false;
        int elem_type = kElemObject;
        size_t byref_value_size = 8u;
    };
    struct MethodInvokeMeta {
        bool is_instance = false;
        bool decl_is_valuetype = false;
        bool is_nis_notify_update = false;
        FastMethodKind fast_kind = FastMethodKind::None;
        uint32_t list_items_off = 0u;
        uint32_t list_size_off = 0u;
        uint32_t list_version_off = 0u;
        uint64_t list_elem_cls = 0u;
        uint32_t param_count = 0u;
        std::vector<MethodParamMeta> params;
        int ret_elem_type = kElemVoid;
        bool ret_is_enum = false;
        RetUnityKind ret_unity_kind = RetUnityKind::None;
    };
    std::unordered_map<uint64_t, MethodInvokeMeta> method_invoke_meta_cache;

    // Dynamically verified IL2CPP memory layout probes (fall back to gcall if unverified).
    bool fast_obj_klass_verified = false;
    bool fast_str_verified = false;
    uint32_t fast_str_len_off = 0u;
    uint32_t fast_str_chars_off = 0u;
    bool fast_arr_len_verified = false;
    uint32_t fast_arr_len_off = 0u;
    bool fast_unbox_verified = false;
    bool fast_direct_ref_write_verified = false;

    // Cached immutable empty Il2CppString* (""), pinned via fixed GC root.
    uint64_t empty_guest_string = 0u;

    // Pinned System.Object[] GC-root pin stack for ScopedWireGcPin (avoids gchandle_new/free).
    // Writes go through guest_write_ref_slot() so incremental Boehm GC write barriers stay exact.
    static constexpr uint32_t kPinStackCap = 1024u;
    uint64_t pin_stack_obj = 0u;
    uint64_t pin_stack_data = 0u;
    uint64_t pin_stack_gchandle = 0u;
    uint32_t pin_stack_depth = 0u;

    // Host-managed strong GCHandle slab pool backed by pinned System.Object[] slabs.
    // Writes go through guest_write_ref_slot() to respect incremental Boehm GC write barriers;
    // releases clear to nullptr directly. Lazily mints a real guest Il2CppGCHandle only if
    // get_gc_handle_intptr() is requested.
    static constexpr uint64_t kHostStrongHandleTag = 0x8000000000000000ULL;
    static constexpr uint32_t kHostStrongSlabSlots = 4096u;
    struct HostStrongSlot {
        uint64_t obj = 0u;
        uint64_t real_gchandle = 0u;
        bool alive = false;
    };
    bool host_strong_pool_enabled = false;
    std::vector<uint64_t> host_strong_slab_objs;
    std::vector<uint64_t> host_strong_slabs;
    std::vector<uint64_t> host_strong_slab_pins;
    std::vector<HostStrongSlot> host_strong_slots;
    std::vector<uint32_t> host_strong_free;

    // Strong GCHandle target cache (IL2CPP uses non-moving Boehm GC; verified at init).
    bool strong_gchandle_cache_enabled = false;
    std::unordered_map<uint64_t, uint64_t> strong_gchandle_targets;

    // Pre-allocated guest frames for nested il2w_invoke_method calls (avoids per-call GuestAlloc).
    static constexpr uint32_t kInvokeFrameSlots = 64u;
    static constexpr uint32_t kInvokeFrameStride = 256u; // 8B exc + 64B params[8] + 128B args[8]
    uint64_t invoke_frame_base = 0u;
    uint32_t invoke_frame_depth = 0u;

    // Fast path for System.String::get_Chars / get_Length and m_CachedPtr field offset.
    uint64_t m_string_get_chars = 0u;
    uint64_t m_string_get_length = 0u;
    std::unordered_map<uint64_t, uint64_t> cached_ptr_offset_by_class;

    // Reusable guest scratch buffer pools to avoid hot-path wire.alloc / wire.free_mem churn.
    std::vector<uint64_t> scratch_pool_64;
    std::vector<uint64_t> scratch_pool_256;

    std::vector<uint64_t> unity_images;
    uint64_t corlib_image = 0u;
    struct CachedMethodEntry {
        uint64_t addr = 0u;
        bool is_icall = false;
    };
    std::unordered_map<uint64_t, std::unordered_map<std::string, std::vector<CachedMethodEntry>>>
        class_methods_cache;

    // Bidirectional NativeAssetObject / host pointer <-> guest proxy memory mapping.
    // Pack 16-byte proxies into 64 KiB guest slabs (4,096 slots/slab) because each raw
    // wire.alloc() reserves at least one 4 KiB page inside ProsceniaWIRE.
    static constexpr uint64_t kProxySlabBytes = 65536u;
    static constexpr uint64_t kProxySlotBytes = 16u;
    static constexpr size_t kProxySlotsPerSlab =
        static_cast<size_t>(kProxySlabBytes / kProxySlotBytes);
    static constexpr size_t kMaxUnownedSpanAllocs = 1024u;
    static constexpr size_t kMaxUnownedSpanBytes = 32u * 1024u * 1024u;
    struct ProxySlabEntry {
        uint64_t base = 0u;
        std::unique_ptr<void*[]> host_ptrs;
    };
    std::vector<uint64_t> proxy_slabs;
    std::vector<ProxySlabEntry> proxy_slab_table;
    std::vector<uint64_t> proxy_free_slots;
    std::unordered_map<void*, uint64_t> host_to_guest_ptr;
    std::unordered_map<uint64_t, void*> guest_to_host_ptr;
    std::unordered_set<uint64_t> unsafe_guest_allocs;
    // Managed-owned span buffers freed explicitly via UnityEngine.Bindings.BindingsAllocator::Free.
    // Never prematurely evicted while managed code may still read or free them.
    std::unordered_map<uint64_t, size_t> span_guest_allocs;
    // Unowned read-only BlittableArrayWrapper buffers (update_flags == 0, e.g. DownloadHandler)
    // that C# does not pass to BindingsAllocator::Free; bounded with a generous FIFO.
    std::unordered_map<uint64_t, size_t> unowned_span_allocs;
    std::deque<uint64_t> unowned_span_fifo;
    size_t unowned_span_bytes = 0u;
    std::unordered_map<std::string, uint64_t> burst_shared_mem;

    // Host readback cache for get_array_data (contiguous view copied from guest memory).
    // Tracks dirty in-place writes made by callers that const_cast get_array_data().
    std::vector<uint8_t> array_read_cache;
    std::vector<uint8_t> array_read_orig;
    uint64_t array_read_guest_data_addr = 0u;

    // Well-known cached guest Il2CppClass* addresses.
    uint64_t cls_object = 0u;
    uint64_t cls_string = 0u;
    uint64_t cls_byte = 0u;
    uint64_t cls_sbyte = 0u;
    uint64_t cls_int16 = 0u;
    uint64_t cls_uint16 = 0u;
    uint64_t cls_char = 0u;
    uint64_t cls_int32 = 0u;
    uint64_t cls_uint32 = 0u;
    uint64_t cls_int64 = 0u;
    uint64_t cls_uint64 = 0u;
    uint64_t cls_single = 0u;
    uint64_t cls_double = 0u;
    uint64_t cls_boolean = 0u;
    uint64_t cls_unity_object = 0u;
    uint64_t cls_serialize_field = 0u;
    uint64_t cls_serialize_ref = 0u;

    std::array<const char*, 16> recent_icalls{};
    uint32_t recent_icall_cursor = 0u;

    // Optional env-gated profiler (PROSCENIA_WIRE_PROFILE=1). Zero overhead when disabled.
    bool prof_enabled = false;
    uint64_t prof_read_calls = 0u;
    uint64_t prof_read_bytes = 0u;
    uint64_t prof_read_ns = 0u;
    uint64_t prof_write_calls = 0u;
    uint64_t prof_write_bytes = 0u;
    uint64_t prof_write_ns = 0u;
    uint64_t prof_call_ex_calls = 0u;
    uint64_t prof_call_ex_ns = 0u;
    uint64_t prof_icall_calls = 0u;
    uint64_t prof_icall_total_ns = 0u;
    uint64_t prof_icall_host_ns = 0u;
    uint64_t prof_steady_start_retired = 0u;
    uint64_t prof_steady_call_ex = 0u;
    uint64_t prof_steady_call_ex_ns = 0u;
    uint64_t prof_steady_icall_calls = 0u;
    uint64_t prof_steady_icall_total_ns = 0u;
    uint64_t prof_steady_icall_host_ns = 0u;
    uint64_t prof_steady_read_calls = 0u;
    uint64_t prof_steady_write_calls = 0u;
    uint64_t prof_steady_alloc_calls = 0u;
    struct ProfEntry {
        uint64_t count = 0u;
        uint64_t total_ns = 0u;
        uint64_t host_ns = 0u;
        uint64_t retired = 0u;
    };
    std::unordered_map<uint64_t, ProfEntry> prof_steady_methods;
    std::unordered_map<const char*, ProfEntry> prof_steady_icalls;
    std::unordered_map<uint64_t, ProfEntry> prof_steady_targets;

    std::recursive_mutex mu;
};

Il2CppWireImpl* get_impl(proscenia_script_host_t* host) noexcept {
    return host ? static_cast<Il2CppWireImpl*>(host->impl) : nullptr;
}

// ---------------------------------------------------------------------------
// Guest memory & call helpers
// ---------------------------------------------------------------------------

struct GuestAlloc {
    Il2CppWireImpl* impl = nullptr;
    uint64_t addr = 0u;
    uint16_t pool_bucket = 0u; // 0 = direct alloc, 64 = scratch_pool_64, 256 = scratch_pool_256

    GuestAlloc() = default;
    GuestAlloc(Il2CppWireImpl* i, uint64_t size) : impl(i) {
        if (!impl || !impl->wh || !impl->wire.alloc || size == 0u) return;
        if (impl->prof_enabled && impl->stats.method_invokes >= 300000u) {
            ++impl->prof_steady_alloc_calls;
        }
        if (size <= 64u) {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            if (!impl->scratch_pool_64.empty()) {
                addr = impl->scratch_pool_64.back();
                impl->scratch_pool_64.pop_back();
                pool_bucket = 64u;
                return;
            }
            addr = impl->wire.alloc(impl->wh, 64u);
            if (addr != 0u) pool_bucket = 64u;
            return;
        }
        if (size <= 256u) {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            if (!impl->scratch_pool_256.empty()) {
                addr = impl->scratch_pool_256.back();
                impl->scratch_pool_256.pop_back();
                pool_bucket = 256u;
                return;
            }
            addr = impl->wire.alloc(impl->wh, 256u);
            if (addr != 0u) pool_bucket = 256u;
            return;
        }
        addr = impl->wire.alloc(impl->wh, size);
    }
    ~GuestAlloc() { reset(); }
    GuestAlloc(const GuestAlloc&) = delete;
    GuestAlloc& operator=(const GuestAlloc&) = delete;
    GuestAlloc(GuestAlloc&& o) noexcept
        : impl(o.impl), addr(o.addr), pool_bucket(o.pool_bucket) {
        o.impl = nullptr;
        o.addr = 0u;
        o.pool_bucket = 0u;
    }
    GuestAlloc& operator=(GuestAlloc&& o) noexcept {
        if (this != &o) {
            reset();
            impl = o.impl;
            addr = o.addr;
            pool_bucket = o.pool_bucket;
            o.impl = nullptr;
            o.addr = 0u;
            o.pool_bucket = 0u;
        }
        return *this;
    }
    void reset() {
        if (impl && impl->wh && addr != 0u) {
            if (pool_bucket == 64u) {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                if (impl->scratch_pool_64.size() < 64u) {
                    impl->scratch_pool_64.push_back(addr);
                    addr = 0u;
                    pool_bucket = 0u;
                    return;
                }
            } else if (pool_bucket == 256u) {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                if (impl->scratch_pool_256.size() < 32u) {
                    impl->scratch_pool_256.push_back(addr);
                    addr = 0u;
                    pool_bucket = 0u;
                    return;
                }
            }
            if (impl->wire.free_mem) {
                (void)impl->wire.free_mem(impl->wh, addr);
            }
        }
        addr = 0u;
        pool_bucket = 0u;
    }
    uint64_t release() noexcept {
        const uint64_t a = addr;
        addr = 0u;
        pool_bucket = 0u;
        return a;
    }
    explicit operator bool() const noexcept { return addr != 0u; }
};

bool guest_read(Il2CppWireImpl* impl, uint64_t addr, void* out, size_t len) {
    if (len == 0u) return true;
    if (!impl || !impl->wh || !impl->wire.read_mem || addr == 0u || !out) return false;
    if (!impl->prof_enabled) {
        return impl->wire.read_mem(impl->wh, addr, static_cast<uint8_t*>(out), len) == 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = impl->wire.read_mem(impl->wh, addr, static_cast<uint8_t*>(out), len) == 0;
    const uint64_t dt = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    ++impl->prof_read_calls;
    impl->prof_read_bytes += len;
    impl->prof_read_ns += dt;
    if (impl->stats.method_invokes >= 300000u) ++impl->prof_steady_read_calls;
    return ok;
}

bool guest_write(Il2CppWireImpl* impl, uint64_t addr, const void* data, size_t len) {
    if (len == 0u) return true;
    if (!impl || !impl->wh || !impl->wire.write_mem || addr == 0u || !data) return false;
    if (!impl->prof_enabled) {
        return impl->wire.write_mem(impl->wh, addr, static_cast<const uint8_t*>(data), len) == 0;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok =
        impl->wire.write_mem(impl->wh, addr, static_cast<const uint8_t*>(data), len) == 0;
    const uint64_t dt = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    ++impl->prof_write_calls;
    impl->prof_write_bytes += len;
    impl->prof_write_ns += dt;
    if (impl->stats.method_invokes >= 300000u) ++impl->prof_steady_write_calls;
    return ok;
}

template <typename T>
bool guest_read_pod(Il2CppWireImpl* impl, uint64_t addr, T& out) {
    return guest_read(impl, addr, &out, sizeof(T));
}

template <typename T>
bool guest_write_pod(Il2CppWireImpl* impl, uint64_t addr, const T& val) {
    return guest_write(impl, addr, &val, sizeof(T));
}

GuestAlloc guest_alloc_cstr(Il2CppWireImpl* impl, std::string_view s) {
    GuestAlloc ga(impl, s.size() + 1u);
    if (!ga) return ga;
    if (!s.empty() && !guest_write(impl, ga.addr, s.data(), s.size())) {
        ga.reset();
        return ga;
    }
    const uint8_t nul = 0u;
    if (!guest_write(impl, ga.addr + s.size(), &nul, 1u)) {
        ga.reset();
    }
    return ga;
}

std::string guest_read_cstr(Il2CppWireImpl* impl, uint64_t addr, size_t max_len = 65536u) {
    std::string out;
    if (!impl || !impl->wh || !impl->wire.read_mem || addr == 0u) return out;
    uint64_t cur = addr;
    while (out.size() < max_len) {
        const size_t page_rem = 4096u - static_cast<size_t>(cur & 0xFFFu);
        const size_t chunk = std::min({size_t{64u}, page_rem, max_len - out.size()});
        char buf[64];
        if (impl->wire.read_mem(impl->wh, cur, reinterpret_cast<uint8_t*>(buf), chunk) != 0) {
            break;
        }
        const void* nul = std::memchr(buf, '\0', chunk);
        if (nul) {
            const size_t n = static_cast<size_t>(static_cast<const char*>(nul) - buf);
            out.append(buf, n);
            return out;
        }
        out.append(buf, chunk);
        cur += static_cast<uint64_t>(chunk);
    }
    return out;
}

std::string guest_read_wstr_utf8(Il2CppWireImpl* impl, uint64_t addr, size_t max_units = 32768u) {
    if (!impl || !impl->wh || !impl->wire.read_mem || addr == 0u) return {};
    std::vector<uint16_t> units;
    units.reserve(64u);
    uint64_t cur = addr;
    while (units.size() < max_units) {
        uint16_t ch = 0u;
        if (!guest_read_pod(impl, cur, ch) || ch == 0u) break;
        units.push_back(ch);
        cur += 2u;
    }
    return utf16_to_utf8(units.data(), static_cast<int32_t>(units.size()));
}

bool call_guest_ex(Il2CppWireImpl* impl, uint64_t target, const uint64_t* args, size_t nargs,
                   uint64_t* out_ret = nullptr, const uint64_t* fp_args = nullptr,
                   uint8_t fp_mask = 0u, uint64_t* out_xmm0 = nullptr,
                   std::string* out_err = nullptr, uint64_t budget_override = 0u) {
    if (!impl || !impl->wh || !impl->wire.call_ex || target == 0u) {
        if (out_err) *out_err = "invalid wire call target";
        return false;
    }
    uint64_t ri = 0u;
    uint64_t rx = 0u;
    char err[512] = {};
    const uint64_t budget = (budget_override != 0u) ? budget_override : impl->call_budget;
    const bool prof = impl->prof_enabled;
    const bool steady = prof && (impl->stats.method_invokes >= 300000u);
    if (steady && impl->prof_steady_start_retired == 0u && impl->wire.retired_instructions) {
        impl->prof_steady_start_retired = impl->wire.retired_instructions(impl->wh);
    }
    const uint64_t ret0 =
        (steady && impl->wire.retired_instructions) ? impl->wire.retired_instructions(impl->wh) : 0u;
    const auto t0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const int32_t rc = impl->wire.call_ex(impl->wh, target, args, nargs, fp_args, fp_mask, budget,
                                          &ri, &rx, err, sizeof(err));
    if (prof) {
        const uint64_t dt = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0)
                .count());
        ++impl->prof_call_ex_calls;
        impl->prof_call_ex_ns += dt;
        if (steady) {
            const uint64_t ret1 =
                impl->wire.retired_instructions ? impl->wire.retired_instructions(impl->wh) : 0u;
            ++impl->prof_steady_call_ex;
            impl->prof_steady_call_ex_ns += dt;
            auto& pe = impl->prof_steady_targets[target];
            ++pe.count;
            pe.total_ns += dt;
            pe.retired += (ret1 - ret0);
        }
    }
    if (rc != 0) {
        if (out_err) {
            *out_err = err[0] ? std::string(err)
                              : (std::string("wire_dllhost_call_ex failed rc=") +
                                 std::to_string(rc));
        }
        return false;
    }
    if (out_ret) *out_ret = ri;
    if (out_xmm0) *out_xmm0 = rx;
    return true;
}

uint64_t gcall0(Il2CppWireImpl* impl, uint64_t fn) {
    uint64_t ret = 0u;
    (void)call_guest_ex(impl, fn, nullptr, 0u, &ret);
    return ret;
}

uint64_t gcall1(Il2CppWireImpl* impl, uint64_t fn, uint64_t a0) {
    const uint64_t args[1] = {a0};
    uint64_t ret = 0u;
    (void)call_guest_ex(impl, fn, args, 1u, &ret);
    return ret;
}

uint64_t gcall2(Il2CppWireImpl* impl, uint64_t fn, uint64_t a0, uint64_t a1) {
    const uint64_t args[2] = {a0, a1};
    uint64_t ret = 0u;
    (void)call_guest_ex(impl, fn, args, 2u, &ret);
    return ret;
}

uint64_t gcall3(Il2CppWireImpl* impl, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2) {
    const uint64_t args[3] = {a0, a1, a2};
    uint64_t ret = 0u;
    (void)call_guest_ex(impl, fn, args, 3u, &ret);
    return ret;
}

// ---------------------------------------------------------------------------
// Guest IL2CPP metadata & string helpers
// ---------------------------------------------------------------------------

void guest_write_ref_slot(Il2CppWireImpl* impl, uint64_t owner_obj, uint64_t slot_addr,
                          uint64_t value_obj);

void pin_recent_guest_object(Il2CppWireImpl* impl, uint64_t obj) {
    if (!impl || obj == 0u || impl->root_ring_data == 0u) return;
    uint64_t slot_addr = 0u;
    uint64_t owner_obj = 0u;
    bool is_fixed = false;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        const uint32_t slot = impl->root_ring_cursor++ & (Il2CppWireImpl::kRootRingSize - 1u);
        slot_addr = impl->root_ring_data + static_cast<uint64_t>(slot) * 8u;
        owner_obj = impl->root_ring_obj;
        is_fixed = impl->root_ring_is_fixed;
    }
    if (is_fixed) {
        (void)guest_write_pod(impl, slot_addr, obj);
    } else {
        guest_write_ref_slot(impl, owner_obj, slot_addr, obj);
    }
}

// Strong temporary GC root for guest objects that must survive multi-allocation loops
// (e.g. populating large string/object arrays where pin_recent_guest_object's ring can wrap).
// Uses a pre-allocated pinned object[] stack when available (zero gchandle_new/free round-trips).
struct ScopedWireGcPin {
    Il2CppWireImpl* impl = nullptr;
    uint64_t handle = 0u;
    uint32_t stack_slot = UINT32_MAX;
    ScopedWireGcPin(Il2CppWireImpl* i, uint64_t obj) : impl(i) {
        if (!impl || obj == 0u) return;
        if (impl->pin_stack_data != 0u && impl->pin_stack_depth < Il2CppWireImpl::kPinStackCap) {
            uint64_t slot_addr = 0u;
            uint64_t owner_obj = 0u;
            {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                if (impl->pin_stack_depth < Il2CppWireImpl::kPinStackCap) {
                    stack_slot = impl->pin_stack_depth++;
                    slot_addr = impl->pin_stack_data + static_cast<uint64_t>(stack_slot) * 8u;
                    owner_obj = impl->pin_stack_obj;
                }
            }
            if (stack_slot != UINT32_MAX) {
                guest_write_ref_slot(impl, owner_obj, slot_addr, obj);
                return;
            }
        }
        if (impl->exp.gchandle_new != 0u && impl->exp.gchandle_free != 0u) {
            handle = gcall2(impl, impl->exp.gchandle_new, obj, 0u);
        }
    }
    ~ScopedWireGcPin() {
        if (!impl) return;
        if (stack_slot != UINT32_MAX) {
            const uint64_t zero = 0u;
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            (void)guest_write_pod(
                impl, impl->pin_stack_data + static_cast<uint64_t>(stack_slot) * 8u, zero);
            if (impl->pin_stack_depth == stack_slot + 1u) {
                --impl->pin_stack_depth;
            }
            return;
        }
        if (handle != 0u && impl->exp.gchandle_free != 0u) {
            (void)gcall1(impl, impl->exp.gchandle_free, handle);
        }
    }
    ScopedWireGcPin(const ScopedWireGcPin&) = delete;
    ScopedWireGcPin& operator=(const ScopedWireGcPin&) = delete;
};

uint64_t guest_string_new(Il2CppWireImpl* impl, std::string_view utf8) {
    if (!impl || impl->exp.string_new_len == 0u) return 0u;
    if (utf8.empty() && impl->empty_guest_string != 0u) {
        return impl->empty_guest_string;
    }
    GuestAlloc ga = guest_alloc_cstr(impl, utf8);
    if (!ga) return 0u;
    const uint64_t s =
        gcall2(impl, impl->exp.string_new_len, ga.addr, static_cast<uint64_t>(utf8.size()));
    if (s != 0u) pin_recent_guest_object(impl, s);
    return s;
}

uint64_t fast_object_get_class(Il2CppWireImpl* impl, uint64_t obj) {
    if (!impl || obj == 0u) return 0u;
    if (impl->fast_obj_klass_verified) {
        uint64_t k = 0u;
        if (guest_read_pod(impl, obj, k)) return k;
    }
    return gcall1(impl, impl->exp.object_get_class, obj);
}

size_t fast_array_length(Il2CppWireImpl* impl, uint64_t array_obj) {
    if (!impl || array_obj == 0u) return 0u;
    if (impl->fast_arr_len_verified) {
        uint64_t len = 0u;
        if (guest_read_pod(impl, array_obj + impl->fast_arr_len_off, len) &&
            len <= 256ULL * 1024ULL * 1024ULL) {
            return static_cast<size_t>(len);
        }
    }
    return static_cast<size_t>(
        static_cast<uint32_t>(gcall1(impl, impl->exp.array_length, array_obj)));
}

int32_t cached_array_element_size(Il2CppWireImpl* impl, uint64_t arr_cls) {
    if (!impl || arr_cls == 0u || impl->exp.array_element_size == 0u) return 0;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->array_elem_size_cache.find(arr_cls);
            it != impl->array_elem_size_cache.end()) {
            return it->second;
        }
    }
    const int32_t esz = static_cast<int32_t>(
        static_cast<uint32_t>(gcall1(impl, impl->exp.array_element_size, arr_cls)));
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->array_elem_size_cache.emplace(arr_cls, esz);
    return esz;
}

uint64_t cached_class_from_system_type(Il2CppWireImpl* impl, uint64_t system_type_obj) {
    if (!impl || system_type_obj == 0u || impl->exp.class_from_system_type == 0u) return 0u;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->system_type_class_cache.find(system_type_obj);
            it != impl->system_type_class_cache.end()) {
            return it->second;
        }
    }
    const uint64_t k = gcall1(impl, impl->exp.class_from_system_type, system_type_obj);
    if (k != 0u && impl->exp.gchandle_new != 0u) {
        bool should_pin = false;
        {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            should_pin = impl->system_type_class_cache.size() < 4096u &&
                         impl->system_type_class_cache.find(system_type_obj) ==
                             impl->system_type_class_cache.end();
        }
        if (should_pin) {
            const uint64_t gh = gcall2(impl, impl->exp.gchandle_new, system_type_obj, 0u);
            if (gh != 0u) {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                auto [it, inserted] = impl->system_type_class_cache.emplace(system_type_obj, k);
                if (inserted) {
                    impl->pinned_system_type_handles.push_back(gh);
                } else if (impl->exp.gchandle_free != 0u) {
                    (void)gcall1(impl, impl->exp.gchandle_free, gh);
                }
            }
        }
    }
    return k;
}

uint64_t cached_field_offset(Il2CppWireImpl* impl, uint64_t field) {
    if (!impl || field == 0u || impl->exp.field_get_offset == 0u) return 0u;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->field_offset_cache.find(field); it != impl->field_offset_cache.end()) {
            return it->second;
        }
    }
    const uint64_t off = gcall1(impl, impl->exp.field_get_offset, field);
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->field_offset_cache.emplace(field, off);
    return off;
}

std::string guest_il2cpp_string_to_utf8(Il2CppWireImpl* impl, uint64_t str_addr) {
    if (!impl || str_addr == 0u) return {};
    if (impl->fast_str_verified) {
        int32_t len = 0;
        if (guest_read_pod(impl, str_addr + impl->fast_str_len_off, len)) {
            if (len <= 0 || len > 16 * 1024 * 1024) return {};
            std::vector<uint16_t> buf(static_cast<size_t>(len));
            if (guest_read(impl, str_addr + impl->fast_str_chars_off, buf.data(),
                           buf.size() * sizeof(uint16_t))) {
                return utf16_to_utf8(buf.data(), len);
            }
        }
    }
    if (impl->exp.string_length == 0u || impl->exp.string_chars == 0u) return {};
    const int32_t len = static_cast<int32_t>(
        static_cast<uint32_t>(gcall1(impl, impl->exp.string_length, str_addr)));
    if (len <= 0 || len > 16 * 1024 * 1024) return {};
    const uint64_t chars_addr = gcall1(impl, impl->exp.string_chars, str_addr);
    if (chars_addr == 0u) return {};
    std::vector<uint16_t> buf(static_cast<size_t>(len));
    if (!guest_read(impl, chars_addr, buf.data(), buf.size() * sizeof(uint16_t))) {
        return {};
    }
    return utf16_to_utf8(buf.data(), len);
}

const std::string& cached_class_name(Il2CppWireImpl* impl, uint64_t klass) {
    static const std::string kEmpty;
    if (!impl || klass == 0u || impl->exp.class_get_name == 0u) return kEmpty;
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    if (auto it = impl->class_name_cache.find(klass); it != impl->class_name_cache.end()) {
        return it->second;
    }
    const uint64_t p = gcall1(impl, impl->exp.class_get_name, klass);
    auto [it, _] = impl->class_name_cache.emplace(klass, guest_read_cstr(impl, p));
    return it->second;
}

const std::string& cached_class_ns(Il2CppWireImpl* impl, uint64_t klass) {
    static const std::string kEmpty;
    if (!impl || klass == 0u || impl->exp.class_get_namespace == 0u) return kEmpty;
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    if (auto it = impl->class_ns_cache.find(klass); it != impl->class_ns_cache.end()) {
        return it->second;
    }
    const uint64_t p = gcall1(impl, impl->exp.class_get_namespace, klass);
    auto [it, _] = impl->class_ns_cache.emplace(klass, guest_read_cstr(impl, p));
    return it->second;
}

uint64_t cached_class_parent(Il2CppWireImpl* impl, uint64_t klass) {
    if (!impl || klass == 0u || impl->exp.class_get_parent == 0u) return 0u;
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    if (auto it = impl->class_parent_cache.find(klass); it != impl->class_parent_cache.end()) {
        return it->second;
    }
    const uint64_t parent = gcall1(impl, impl->exp.class_get_parent, klass);
    impl->class_parent_cache.emplace(klass, parent);
    return parent;
}

int32_t guest_class_value_size(Il2CppWireImpl* impl, uint64_t klass) {
    if (!impl || klass == 0u || impl->exp.class_value_size == 0u) return 0;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->class_value_size_cache.find(klass);
            it != impl->class_value_size_cache.end()) {
            return it->second;
        }
    }
    GuestAlloc g_align(impl, 4u);
    const uint32_t zero = 0u;
    if (g_align) (void)guest_write_pod(impl, g_align.addr, zero);
    const int32_t sz = static_cast<int32_t>(
        static_cast<uint32_t>(gcall2(impl, impl->exp.class_value_size, klass, g_align.addr)));
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->class_value_size_cache.emplace(klass, sz);
    return sz;
}

bool guest_class_is_valuetype(Il2CppWireImpl* impl, uint64_t klass) {
    if (!impl || klass == 0u || impl->exp.class_is_valuetype == 0u) return false;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->class_is_valuetype_cache.find(klass);
            it != impl->class_is_valuetype_cache.end()) {
            return it->second;
        }
    }
    const bool v = ((gcall1(impl, impl->exp.class_is_valuetype, klass) & 0xFFu) != 0u);
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->class_is_valuetype_cache.emplace(klass, v);
    return v;
}

bool guest_class_is_enum(Il2CppWireImpl* impl, uint64_t klass) {
    if (!impl || klass == 0u || impl->exp.class_is_enum == 0u) return false;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->class_is_enum_cache.find(klass);
            it != impl->class_is_enum_cache.end()) {
            return it->second;
        }
    }
    const bool v = ((gcall1(impl, impl->exp.class_is_enum, klass) & 0xFFu) != 0u);
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->class_is_enum_cache.emplace(klass, v);
    return v;
}

bool guest_class_is_interface(Il2CppWireImpl* impl, uint64_t klass) {
    if (!impl || klass == 0u || impl->exp.class_is_interface == 0u) return false;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->class_is_interface_cache.find(klass);
            it != impl->class_is_interface_cache.end()) {
            return it->second;
        }
    }
    const bool v = ((gcall1(impl, impl->exp.class_is_interface, klass) & 0xFFu) != 0u);
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->class_is_interface_cache.emplace(klass, v);
    return v;
}

bool guest_class_is_assignable_from(Il2CppWireImpl* impl, uint64_t target, uint64_t other) {
    if (!impl || target == 0u || other == 0u || impl->exp.class_is_assignable_from == 0u) {
        return false;
    }
    if (target == other) return true;
    const Il2CppWireImpl::ClassPairKey key{target, other};
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->class_assignable_cache.find(key);
            it != impl->class_assignable_cache.end()) {
            return it->second;
        }
    }
    const bool v =
        ((gcall2(impl, impl->exp.class_is_assignable_from, target, other) & 0xFFu) != 0u);
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->class_assignable_cache.emplace(key, v);
    return v;
}

uint64_t guest_class_from_name(Il2CppWireImpl* impl, uint64_t img, const char* ns,
                               const char* name) {
    if (!impl || img == 0u || !name || !name[0] || impl->exp.class_from_name == 0u) return 0u;
    GuestAlloc g_ns = guest_alloc_cstr(impl, ns ? ns : "");
    GuestAlloc g_nm = guest_alloc_cstr(impl, name);
    if (!g_ns || !g_nm) return 0u;
    return gcall3(impl, impl->exp.class_from_name, img, g_ns.addr, g_nm.addr);
}

uint64_t find_class_in_image(Il2CppWireImpl* impl, uint64_t img, const char* ns, const char* name) {
    if (!impl || img == 0u || !name || !name[0]) return 0u;
    const std::string_view ns_sv = ns ? std::string_view(ns) : std::string_view{};
    std::string key;
    key.reserve(24u + ns_sv.size() + std::strlen(name));
    key.append(std::to_string(img));
    key.push_back('\x1f');
    key.append(ns_sv);
    key.push_back('\x1f');
    key.append(name);
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->image_class_cache.find(key); it != impl->image_class_cache.end()) {
            return it->second;
        }
    }
    uint64_t result = 0u;
    std::string_view nv(name);
    const size_t sep = nv.find_first_of("+/");
    if (sep == std::string_view::npos) {
        result = guest_class_from_name(impl, img, ns, name);
    } else {
        const std::string outer(nv.substr(0u, sep));
        uint64_t cur = guest_class_from_name(impl, img, ns, outer.c_str());
        size_t pos = sep + 1u;
        while (cur != 0u && pos < nv.size()) {
            const size_t next = nv.find_first_of("+/", pos);
            const std::string_view part =
                (next == std::string_view::npos) ? nv.substr(pos) : nv.substr(pos, next - pos);
            uint64_t found = 0u;
            GuestAlloc g_iter(impl, 8u);
            if (g_iter && impl->exp.class_get_nested_types != 0u) {
                const uint64_t zero = 0u;
                (void)guest_write_pod(impl, g_iter.addr, zero);
                while (uint64_t nested = gcall2(impl, impl->exp.class_get_nested_types, cur,
                                                g_iter.addr)) {
                    if (cached_class_name(impl, nested) == part) {
                        found = nested;
                        break;
                    }
                }
            }
            cur = found;
            if (next == std::string_view::npos) break;
            pos = next + 1u;
        }
        result = cur;
    }
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->image_class_cache.emplace(std::move(key), result);
    return result;
}

uint64_t find_class_any_image(Il2CppWireImpl* impl, const char* ns, const char* name) {
    if (!impl || !name || !name[0]) return 0u;
    const std::string_view ns_sv = ns ? std::string_view(ns) : std::string_view{};
    std::string cache_key;
    cache_key.reserve(ns_sv.size() + 1u + std::strlen(name));
    cache_key.append(ns_sv);
    cache_key.push_back('\x1f');
    cache_key.append(name);
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->class_lookup_cache.find(cache_key);
            it != impl->class_lookup_cache.end()) {
            return it->second;
        }
    }

    uint64_t found = 0u;
    if (ns_sv.starts_with("UnityEngine")) {
        for (uint64_t img : impl->unity_images) {
            if (uint64_t c = find_class_in_image(impl, img, ns, name)) {
                found = c;
                break;
            }
        }
    } else if (ns_sv.starts_with("System") && impl->corlib_image != 0u) {
        found = find_class_in_image(impl, impl->corlib_image, ns, name);
    }
    if (found == 0u) {
        for (uint64_t img : impl->all_images) {
            if (uint64_t c = find_class_in_image(impl, img, ns, name)) {
                found = c;
                break;
            }
        }
    }
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->class_lookup_cache.emplace(std::move(cache_key), found);
    return found;
}

uint64_t find_field_recursive(Il2CppWireImpl* impl, uint64_t klass, const char* field_name) {
    if (!impl || klass == 0u || !field_name || impl->exp.class_get_field_from_name == 0u) {
        return 0u;
    }
    Il2CppWireImpl::FieldLookupKey key{klass, field_name};
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->field_lookup_cache.find(key); it != impl->field_lookup_cache.end()) {
            return it->second;
        }
    }
    GuestAlloc g_name = guest_alloc_cstr(impl, field_name);
    if (!g_name) return 0u;
    uint64_t found = 0u;
    for (uint64_t c = klass; c != 0u; c = cached_class_parent(impl, c)) {
        if (uint64_t f = gcall2(impl, impl->exp.class_get_field_from_name, c, g_name.addr)) {
            found = f;
            break;
        }
    }
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->field_lookup_cache.emplace(std::move(key), found);
    return found;
}

Il2CppWireImpl::CachedFieldInfo cached_field_info(Il2CppWireImpl* impl, uint64_t f) {
    Il2CppWireImpl::CachedFieldInfo info{};
    if (!impl || f == 0u) return info;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->field_info_cache.find(f); it != impl->field_info_cache.end()) {
            return it->second;
        }
    }
    info.offset = cached_field_offset(impl, f);
    const int flags = static_cast<int>(
        static_cast<int32_t>(gcall1(impl, impl->exp.field_get_flags, f)));
    info.is_static = ((flags & 0x10) != 0);
    const uint64_t ft = gcall1(impl, impl->exp.field_get_type, f);
    size_t sz = 8u;
    if (ft != 0u) {
        const int et =
            static_cast<int>(static_cast<int32_t>(gcall1(impl, impl->exp.type_get_type, ft)));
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
                const uint64_t vk = gcall1(impl, impl->exp.class_from_il2cpp_type, ft);
                const int32_t vsz = guest_class_value_size(impl, vk);
                if (vsz > 0) sz = static_cast<size_t>(vsz);
                break;
            }
            default: break;
        }
    }
    info.byte_size = sz;
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->field_info_cache.emplace(f, info);
    return info;
}

const Il2CppWireImpl::MethodInvokeMeta& cached_method_invoke_meta(Il2CppWireImpl* impl,
                                                                  uint64_t method_h) {
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->method_invoke_meta_cache.find(method_h);
            it != impl->method_invoke_meta_cache.end()) {
            return it->second;
        }
    }
    Il2CppWireImpl::MethodInvokeMeta meta{};
    meta.is_instance = ((gcall1(impl, impl->exp.method_is_instance, method_h) & 0xFFu) != 0u);
    const uint64_t decl = gcall1(impl, impl->exp.method_get_class, method_h);
    if (meta.is_instance) {
        meta.decl_is_valuetype = (decl != 0u && guest_class_is_valuetype(impl, decl));
    }
    if (!meta.is_instance && decl != 0u &&
        cached_class_name(impl, decl) == "NativeInputSystem" &&
        cached_class_ns(impl, decl) == "UnityEngineInternal.Input") {
        const uint64_t mname_p = gcall1(impl, impl->exp.method_get_name, method_h);
        if (mname_p != 0u && guest_read_cstr(impl, mname_p) == "NotifyUpdate") {
            meta.is_nis_notify_update = true;
        }
    }
    meta.param_count =
        static_cast<uint32_t>(gcall1(impl, impl->exp.method_get_param_count, method_h));
    meta.params.resize(meta.param_count);
    for (uint32_t i = 0; i < meta.param_count; ++i) {
        const uint64_t pt = gcall2(impl, impl->exp.method_get_param, method_h, i);
        auto& pm = meta.params[i];
        pm.byref = (pt != 0u && ((gcall1(impl, impl->exp.type_is_byref, pt) & 0xFFu) != 0u));
        pm.elem_type =
            pt != 0u
                ? static_cast<int>(static_cast<int32_t>(gcall1(impl, impl->exp.type_get_type, pt)))
                : kElemObject;
        if (pm.byref && pt != 0u && impl->exp.class_from_il2cpp_type != 0u) {
            const uint64_t vk = gcall1(impl, impl->exp.class_from_il2cpp_type, pt);
            if (vk != 0u && guest_class_is_valuetype(impl, vk)) {
                const int32_t vsz = guest_class_value_size(impl, vk);
                if (vsz > 0) pm.byref_value_size = static_cast<size_t>(std::clamp(vsz, 1, 4096));
            }
        }
    }
    const uint64_t rt = gcall1(impl, impl->exp.method_get_return_type, method_h);
    meta.ret_elem_type =
        rt != 0u
            ? static_cast<int>(static_cast<int32_t>(gcall1(impl, impl->exp.type_get_type, rt)))
            : kElemVoid;
    if (meta.ret_elem_type == kElemValueType && rt != 0u) {
        const uint64_t rk = gcall1(impl, impl->exp.class_from_il2cpp_type, rt);
        if (rk != 0u) {
            if (guest_class_is_enum(impl, rk)) {
                meta.ret_is_enum = true;
            } else if (cached_class_ns(impl, rk) == "UnityEngine") {
                const std::string& nm = cached_class_name(impl, rk);
                if (nm == "Vector2") meta.ret_unity_kind = Il2CppWireImpl::RetUnityKind::Vec2;
                else if (nm == "Vector3") meta.ret_unity_kind = Il2CppWireImpl::RetUnityKind::Vec3;
                else if (nm == "Vector4" || nm == "Color" || nm == "Rect") {
                    meta.ret_unity_kind = Il2CppWireImpl::RetUnityKind::Vec4;
                } else if (nm == "Quaternion") {
                    meta.ret_unity_kind = Il2CppWireImpl::RetUnityKind::Quat;
                }
            }
        }
    }
    // Detect System.Collections.Generic.List`1<RefType>::Add(T) / Clear() for direct guest-memory
    // fast path (only when GC write barrier is verified trivial and T is a reference type).
    if (meta.is_instance && !meta.decl_is_valuetype && decl != 0u &&
        meta.ret_elem_type == kElemVoid &&
        ((meta.param_count == 1u &&
          (meta.params[0].elem_type == kElemClass || meta.params[0].elem_type == kElemObject ||
           meta.params[0].elem_type == kElemString || meta.params[0].elem_type == kElemSzArray ||
           meta.params[0].elem_type == kElemArray)) ||
         meta.param_count == 0u) &&
        impl->fast_arr_len_verified && impl->fast_direct_ref_write_verified &&
        cached_class_ns(impl, decl) == "System.Collections.Generic" &&
        cached_class_name(impl, decl) == "List`1") {
        const uint64_t mname_p = gcall1(impl, impl->exp.method_get_name, method_h);
        const std::string mnm = mname_p ? guest_read_cstr(impl, mname_p) : std::string{};
        const bool is_add = (mnm == "Add" && meta.param_count == 1u);
        const bool is_clear = (mnm == "Clear" && meta.param_count == 0u);
        if (is_add || is_clear) {
            const uint64_t f_items = find_field_recursive(impl, decl, "_items");
            const uint64_t f_size = find_field_recursive(impl, decl, "_size");
            const uint64_t f_ver = find_field_recursive(impl, decl, "_version");
            if (f_items != 0u && f_size != 0u && f_ver != 0u) {
                const auto fi_items = cached_field_info(impl, f_items);
                const auto fi_size = cached_field_info(impl, f_size);
                const auto fi_ver = cached_field_info(impl, f_ver);
                if (!fi_items.is_static && !fi_size.is_static && !fi_ver.is_static &&
                    fi_items.byte_size == 8u && fi_size.byte_size == 4u &&
                    fi_ver.byte_size == 4u && fi_items.offset >= impl->cached_obj_hdr_size &&
                    fi_size.offset >= impl->cached_obj_hdr_size &&
                    fi_ver.offset >= impl->cached_obj_hdr_size) {
                    const uint64_t it = gcall1(impl, impl->exp.field_get_type, f_items);
                    const uint64_t ak = it ? gcall1(impl, impl->exp.class_from_il2cpp_type, it) : 0u;
                    const uint64_t ek = ak ? gcall1(impl, impl->exp.class_get_element_class, ak) : 0u;
                    if (ek != 0u && !guest_class_is_valuetype(impl, ek) &&
                        cached_array_element_size(impl, ak) == 8) {
                        meta.fast_kind = is_add ? Il2CppWireImpl::FastMethodKind::ListRefAdd
                                                : Il2CppWireImpl::FastMethodKind::ListRefClear;
                        meta.list_items_off = static_cast<uint32_t>(fi_items.offset);
                        meta.list_size_off = static_cast<uint32_t>(fi_size.offset);
                        meta.list_version_off = static_cast<uint32_t>(fi_ver.offset);
                        meta.list_elem_cls = ek;
                    }
                }
            }
        }
    }
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    auto [it, _] = impl->method_invoke_meta_cache.emplace(method_h, std::move(meta));
    return it->second;
}

// ---------------------------------------------------------------------------
// Cross-address-space NativeAssetObject / pointer proxy mapping
// ---------------------------------------------------------------------------

// Maps a host NativeAssetObject* (whose first 16 bytes are {magic, instance_id, class_id})
// to a stable 16-byte guest proxy inside a 64 KiB slab so managed unsafe reads of
// *(int*)(m_CachedPtr + 8) succeed without wasting a 4 KiB page per object.
uint64_t map_cached_ptr_to_guest(Il2CppWireImpl* impl, void* host_ptr) {
    if (!impl || !host_ptr) return 0u;
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    auto it = impl->host_to_guest_ptr.find(host_ptr);
    uint64_t g_addr = (it != impl->host_to_guest_ptr.end()) ? it->second : 0u;
    if (g_addr == 0u && impl->wh && impl->wire.alloc) {
        if (impl->proxy_free_slots.empty()) {
            const uint64_t slab = impl->wire.alloc(impl->wh, Il2CppWireImpl::kProxySlabBytes);
            if (slab != 0u) {
                impl->proxy_slabs.push_back(slab);
                Il2CppWireImpl::ProxySlabEntry entry{};
                entry.base = slab;
                entry.host_ptrs = std::make_unique<void*[]>(Il2CppWireImpl::kProxySlotsPerSlab);
                impl->proxy_slab_table.push_back(std::move(entry));
                const size_t count = Il2CppWireImpl::kProxySlotsPerSlab;
                impl->proxy_free_slots.reserve(impl->proxy_free_slots.size() + count);
                for (size_t i = count; i > 0u; --i) {
                    impl->proxy_free_slots.push_back(
                        slab + static_cast<uint64_t>(i - 1u) * Il2CppWireImpl::kProxySlotBytes);
                }
            }
        }
        if (!impl->proxy_free_slots.empty()) {
            g_addr = impl->proxy_free_slots.back();
            impl->proxy_free_slots.pop_back();
            impl->host_to_guest_ptr.emplace(host_ptr, g_addr);
            impl->guest_to_host_ptr.emplace(g_addr, host_ptr);
            for (auto& se : impl->proxy_slab_table) {
                if (g_addr >= se.base && g_addr < se.base + Il2CppWireImpl::kProxySlabBytes) {
                    const size_t idx =
                        static_cast<size_t>((g_addr - se.base) / Il2CppWireImpl::kProxySlotBytes);
                    se.host_ptrs[idx] = host_ptr;
                    break;
                }
            }
        }
    }
    if (g_addr != 0u) {
        // Mirror first 16 bytes (magic + instance_id + class_id) into guest proxy.
        (void)guest_write(impl, g_addr, host_ptr, 16u);
        return g_addr;
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(host_ptr));
}

void track_span_guest_alloc(Il2CppWireImpl* impl, uint64_t gbuf, size_t nbytes,
                            bool owned_by_bindings_allocator) {
    if (!impl || gbuf == 0u) return;
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    if (owned_by_bindings_allocator) {
        impl->span_guest_allocs.emplace(gbuf, nbytes);
        return;
    }
    while (!impl->unowned_span_fifo.empty() &&
           impl->unowned_span_allocs.find(impl->unowned_span_fifo.front()) ==
               impl->unowned_span_allocs.end()) {
        impl->unowned_span_fifo.pop_front();
    }
    auto [it, inserted] = impl->unowned_span_allocs.emplace(gbuf, nbytes);
    if (inserted) {
        impl->unowned_span_bytes += nbytes;
        impl->unowned_span_fifo.push_back(gbuf);
    }
    while ((impl->unowned_span_allocs.size() > Il2CppWireImpl::kMaxUnownedSpanAllocs ||
            impl->unowned_span_bytes > Il2CppWireImpl::kMaxUnownedSpanBytes) &&
           !impl->unowned_span_fifo.empty()) {
        const uint64_t victim = impl->unowned_span_fifo.front();
        impl->unowned_span_fifo.pop_front();
        if (victim == gbuf) break;
        if (auto vit = impl->unowned_span_allocs.find(victim);
            vit != impl->unowned_span_allocs.end()) {
            impl->unowned_span_bytes = (impl->unowned_span_bytes >= vit->second)
                                           ? (impl->unowned_span_bytes - vit->second)
                                           : 0u;
            impl->unowned_span_allocs.erase(vit);
            if (impl->wh && impl->wire.free_mem) {
                (void)impl->wire.free_mem(impl->wh, victim);
            }
        }
    }
}

uint64_t translate_host_ptr_to_guest(Il2CppWireImpl* impl, void* host_ptr) {
    if (!host_ptr) return 0u;
    if (impl) {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->host_to_guest_ptr.find(host_ptr); it != impl->host_to_guest_ptr.end()) {
            return it->second;
        }
    }
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(host_ptr));
}

void* translate_guest_ptr_to_host(Il2CppWireImpl* impl, uint64_t guest_ptr) {
    if (guest_ptr == 0u) return nullptr;
    if (impl) {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        for (const auto& se : impl->proxy_slab_table) {
            if (guest_ptr >= se.base && guest_ptr < se.base + Il2CppWireImpl::kProxySlabBytes) {
                const uint64_t off = guest_ptr - se.base;
                if ((off & (Il2CppWireImpl::kProxySlotBytes - 1u)) == 0u) {
                    void* hp = se.host_ptrs[static_cast<size_t>(off / Il2CppWireImpl::kProxySlotBytes)];
                    if (hp) return hp;
                }
                break;
            }
        }
        if (auto it = impl->guest_to_host_ptr.find(guest_ptr);
            it != impl->guest_to_host_ptr.end()) {
            return it->second;
        }
    }
    return reinterpret_cast<void*>(static_cast<uintptr_t>(guest_ptr));
}

// ---------------------------------------------------------------------------
// Win64 x64 ABI parameter / return classification & guest-to-host callback
// ---------------------------------------------------------------------------

Win64ParamPlan classify_win64_param(Il2CppWireImpl* impl, uint64_t il2cpp_type) {
    Win64ParamPlan pp{};
    if (!impl || il2cpp_type == 0u) return pp;

    const bool is_byref = impl->exp.type_is_byref != 0u &&
                          ((gcall1(impl, impl->exp.type_is_byref, il2cpp_type) & 0xFFu) != 0u);
    const int et = static_cast<int>(
        static_cast<int32_t>(gcall1(impl, impl->exp.type_get_type, il2cpp_type)));

    if (is_byref) {
        uint64_t vk = impl->exp.class_from_il2cpp_type
                          ? gcall1(impl, impl->exp.class_from_il2cpp_type, il2cpp_type)
                          : 0u;
        if (vk != 0u) {
            const std::string& ns = cached_class_ns(impl, vk);
            const std::string& nm = cached_class_name(impl, vk);
            if (ns == "UnityEngine.Bindings" && nm == "ManagedSpanWrapper") {
                return {Win64ParamKind::ByRefSpan, 16u};
            }
            if (ns == "UnityEngine.Bindings" && nm == "BlittableArrayWrapper") {
                return {Win64ParamKind::ByRefBlitArray, 16u};
            }
            if (guest_class_is_valuetype(impl, vk)) {
                const int32_t sz = guest_class_value_size(impl, vk);
                return {Win64ParamKind::ByRef,
                        static_cast<uint16_t>(std::clamp(sz, 1, 4096))};
            }
        }
        uint16_t sz = 8u;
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
            default: sz = 8u; break;
        }
        return {Win64ParamKind::ByRef, sz};
    }

    switch (et) {
        case kElemBoolean: return {Win64ParamKind::Bool, 1u};
        case kElemI1:
        case kElemI2:
        case kElemI4: return {Win64ParamKind::I32, 4u};
        case kElemU1:
        case kElemU2:
        case kElemChar:
        case kElemU4: return {Win64ParamKind::U32, 4u};
        case kElemI8: return {Win64ParamKind::I64, 8u};
        case kElemU8: return {Win64ParamKind::U64, 8u};
        case kElemR4: return {Win64ParamKind::F32, 4u};
        case kElemR8: return {Win64ParamKind::F64, 8u};
        case kElemString: return {Win64ParamKind::String, 8u};
        case kElemPtr:
        case kElemByRef:
        case kElemI:
        case kElemU: return {Win64ParamKind::Ptr, 8u};
        case kElemValueType: {
            const uint64_t vk = impl->exp.class_from_il2cpp_type
                                    ? gcall1(impl, impl->exp.class_from_il2cpp_type, il2cpp_type)
                                    : 0u;
            if (vk != 0u) {
                if (guest_class_is_enum(impl, vk)) {
                    const uint64_t bt = impl->exp.class_enum_basetype
                                            ? gcall1(impl, impl->exp.class_enum_basetype, vk)
                                            : 0u;
                    return bt ? classify_win64_param(impl, bt) : Win64ParamPlan{Win64ParamKind::I32, 4u};
                }
                const std::string& ns = cached_class_ns(impl, vk);
                const std::string& nm = cached_class_name(impl, vk);
                if (ns == "UnityEngine") {
                    if (nm == "Vector2") return {Win64ParamKind::Vec2, 8u};
                    if (nm == "Vector3") return {Win64ParamKind::Vec3, 12u};
                    if (nm == "Vector4" || nm == "Color" || nm == "Rect") {
                        return {Win64ParamKind::Vec4, 16u};
                    }
                    if (nm == "Quaternion") return {Win64ParamKind::Quat, 16u};
                }
                const int32_t sz = guest_class_value_size(impl, vk);
                if (sz == 4) return {Win64ParamKind::I32, 4u};
                if (sz > 0 && win64_is_register_sized_struct(static_cast<uint32_t>(sz))) {
                    return {Win64ParamKind::StructByVal, static_cast<uint16_t>(sz)};
                }
                return {Win64ParamKind::StructIndirect,
                        static_cast<uint16_t>(std::clamp(sz, 1, 4096))};
            }
            return {Win64ParamKind::Object, 8u};
        }
        default:
            return {Win64ParamKind::Object, 8u};
    }
}

Win64RetKind classify_win64_return(Il2CppWireImpl* impl, uint64_t il2cpp_type) {
    if (!impl || il2cpp_type == 0u) return Win64RetKind::Gp;
    const int et = static_cast<int>(
        static_cast<int32_t>(gcall1(impl, impl->exp.type_get_type, il2cpp_type)));
    if (et == kElemR4) return Win64RetKind::F32;
    if (et == kElemR8) return Win64RetKind::F64;
    if (et == kElemValueType) {
        const uint64_t vk = impl->exp.class_from_il2cpp_type
                                ? gcall1(impl, impl->exp.class_from_il2cpp_type, il2cpp_type)
                                : 0u;
        if (vk != 0u && !guest_class_is_enum(impl, vk)) {
            const std::string& ns = cached_class_ns(impl, vk);
            const std::string& nm = cached_class_name(impl, vk);
            if (ns == "UnityEngine") {
                if (nm == "Vector2") return Win64RetKind::Vec2;
                if (nm == "Vector3") return Win64RetKind::Vec3;
                if (nm == "Vector4" || nm == "Color" || nm == "Rect" || nm == "Quaternion") {
                    return Win64RetKind::Vec4;
                }
            }
        }
    }
    return Win64RetKind::Gp;
}

struct HostManagedSpanWrapper {
    void* begin = nullptr;
    int32_t length = 0;
};

struct GuestManagedSpanWrapper {
    uint64_t begin = 0u;
    int32_t length = 0;
    int32_t pad = 0;
};

struct HostBlittableArrayWrapper {
    void* data = nullptr;
    int32_t size = 0;
    int32_t update_flags = 0;
};

struct GuestBlittableArrayWrapper {
    uint64_t data = 0u;
    int32_t size = 0;
    int32_t update_flags = 0;
};

struct ByRefWriteback {
    enum class Mode : uint8_t { Raw, Span, BlitArray };
    Mode mode = Mode::Raw;
    uint64_t guest_addr = 0u;
    void* host_ptr = nullptr;
    void* orig_inner_ptr = nullptr;
    uint64_t orig_guest_begin = 0u;
    size_t orig_nbytes = 0u;
    size_t elem_size = 1u;
    bool in_place_writeback = false;
    size_t byte_size = 0u;
};

void flush_dirty_array_cache(Il2CppWireImpl* impl) {
    if (!impl || impl->array_read_guest_data_addr == 0u) return;
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    if (impl->array_read_guest_data_addr != 0u && !impl->array_read_cache.empty() &&
        impl->array_read_cache.size() == impl->array_read_orig.size() &&
        std::memcmp(impl->array_read_cache.data(), impl->array_read_orig.data(),
                    impl->array_read_cache.size()) != 0) {
        (void)guest_write(impl, impl->array_read_guest_data_addr, impl->array_read_cache.data(),
                          impl->array_read_cache.size());
        impl->array_read_orig = impl->array_read_cache;
    }
}

IcallSpecialKind classify_icall_special(std::string_view sig) {
    if (sig == "UnityEngine.Bindings.BindingsAllocator::Free") {
        return IcallSpecialKind::BindingsAllocatorFree;
    }
    if (sig.find("BurstCompilerService::GetOrCreateSharedMemory") != std::string_view::npos) {
        return IcallSpecialKind::BurstGetOrCreateSharedMemory;
    }
    if (sig.starts_with("Unity.Collections.LowLevel.Unsafe.UnsafeUtility::")) {
        const std::string_view mname = sig.substr(49u);
        if (mname.starts_with("Malloc")) return IcallSpecialKind::UnsafeMalloc;
        if (mname.starts_with("Free")) return IcallSpecialKind::UnsafeFree;
        if (mname.starts_with("MemClear")) return IcallSpecialKind::UnsafeMemClear;
        if (mname.starts_with("MemSet")) return IcallSpecialKind::UnsafeMemSet;
        if (mname.starts_with("MemCpy")) return IcallSpecialKind::UnsafeMemCpy;
        if (mname.starts_with("MemMove")) return IcallSpecialKind::UnsafeMemMove;
        if (mname.starts_with("MemCmp")) return IcallSpecialKind::UnsafeMemCmp;
    }
    if (sig.find("Mesh::InternalSetVertexBufferData") != std::string_view::npos) {
        return IcallSpecialKind::MeshSetVertexBufferData;
    }
    if (sig.find("Mesh::InternalSetIndexBufferData") != std::string_view::npos) {
        return IcallSpecialKind::MeshSetIndexBufferData;
    }
    if (sig.find("GetComponentFastPath") != std::string_view::npos) {
        return IcallSpecialKind::GetComponentFastPath;
    }
    if (sig == "Unity.Jobs.LowLevel.Unsafe.JobsUtility::Schedule_Injected" ||
        sig == "Unity.Jobs.LowLevel.Unsafe.JobsUtility::ScheduleParallelFor_Injected") {
        return IcallSpecialKind::JobsSchedule;
    }
    if (sig.find("UnityEngine.Application::get_dataPath") != std::string_view::npos ||
        sig.find("UnityEngine.Application::get_streamingAssetsPath") != std::string_view::npos) {
        return IcallSpecialKind::AppGuestPath;
    }
    if (sig.find("CreateJobReflectionData") != std::string_view::npos) {
        return IcallSpecialKind::CreateJobReflectionData;
    }
    return IcallSpecialKind::None;
}

int32_t icall_trampoline_cb(WireDllHost* /*wh*/, void* user_data,
                            wire_dllhost_call_frame_t* frame) {
    if (!user_data || !frame) return -1;
    const auto* slot = static_cast<const IcallTrampolineSlot*>(user_data);
    if (!slot->fn || !slot->host || !slot->impl) {
        frame->ret_rax = 0u;
        frame->ret_xmm0 = 0u;
        frame->ret_flags = 0u;
        return 0;
    }

    auto* impl = slot->impl;
    ++impl->stats.icall_invokes;
    const bool prof = impl->prof_enabled;
    const auto prof_ic_t0 =
        prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    impl->recent_icalls[impl->recent_icall_cursor++ & 15u] = slot->signature.c_str();
    static const int trace_icalls = []() {
        const char* e = std::getenv("PROSCENIA_TRACE_ICALLS");
        return (e && e[0]) ? std::atoi(e) : 0;
    }();
    if (trace_icalls >= 2) {
        std::fprintf(stderr, "[IL2CPP-WIRE-CALL#%llu] %s (rcx=0x%llx rdx=0x%llx r8=0x%llx r9=0x%llx)\n",
                     static_cast<unsigned long long>(impl->stats.icall_invokes),
                     slot->signature.c_str(), static_cast<unsigned long long>(frame->rcx),
                     static_cast<unsigned long long>(frame->rdx),
                     static_cast<unsigned long long>(frame->r8),
                     static_cast<unsigned long long>(frame->r9));
        std::fflush(stderr);
    }

    const IcallSpecialKind special = slot->special;
    if (special != IcallSpecialKind::None) {
        // Intercept BindingsAllocator::Free for guest buffers allocated during span copy-out.
        if (special == IcallSpecialKind::BindingsAllocatorFree) {
            const uint64_t gptr = frame->rcx;
            if (gptr != 0u) {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                if (auto sit = impl->span_guest_allocs.find(gptr);
                    sit != impl->span_guest_allocs.end()) {
                    impl->span_guest_allocs.erase(sit);
                    if (impl->wire.free_mem) {
                        (void)impl->wire.free_mem(impl->wh, gptr);
                    }
                    frame->ret_rax = 0u;
                    frame->ret_flags = 0u;
                    return 0;
                }
                if (auto uit = impl->unowned_span_allocs.find(gptr);
                    uit != impl->unowned_span_allocs.end()) {
                    impl->unowned_span_bytes = (impl->unowned_span_bytes >= uit->second)
                                                   ? (impl->unowned_span_bytes - uit->second)
                                                   : 0u;
                    impl->unowned_span_allocs.erase(uit);
                    if (impl->wire.free_mem) {
                        (void)impl->wire.free_mem(impl->wh, gptr);
                    }
                    frame->ret_rax = 0u;
                    frame->ret_flags = 0u;
                    return 0;
                }
            }
        } else if (special == IcallSpecialKind::BurstGetOrCreateSharedMemory) {
            uint8_t hash_bytes[16] = {};
            if (frame->rcx != 0u) (void)guest_read(impl, frame->rcx, hash_bytes, sizeof(hash_bytes));
            const uint32_t req_sz = std::max<uint32_t>(16u, static_cast<uint32_t>(frame->rdx));
            const std::string key(reinterpret_cast<const char*>(hash_bytes), sizeof(hash_bytes));
            uint64_t gaddr = 0u;
            {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                if (auto it = impl->burst_shared_mem.find(key); it != impl->burst_shared_mem.end()) {
                    gaddr = it->second;
                } else if (impl->wire.alloc && req_sz <= 64u * 1024u * 1024u) {
                    gaddr = impl->wire.alloc(impl->wh, req_sz);
                    if (gaddr != 0u) {
                        std::vector<uint8_t> zeros(req_sz, 0u);
                        (void)guest_write(impl, gaddr, zeros.data(), zeros.size());
                        impl->burst_shared_mem.emplace(key, gaddr);
                    }
                }
            }
            frame->ret_rax = gaddr;
            frame->ret_xmm0 = 0u;
            frame->ret_flags = 0u;
            return 0;
        } else if (special == IcallSpecialKind::UnsafeMalloc) {
            const int64_t sz = static_cast<int64_t>(frame->rcx);
            uint64_t gaddr = 0u;
            if (sz > 0 && sz <= 256LL * 1024 * 1024 && impl->wire.alloc) {
                const uint64_t alloc_sz = static_cast<uint64_t>(sz);
                gaddr = impl->wire.alloc(impl->wh, alloc_sz);
                if (gaddr != 0u) {
                    static const uint8_t kZeros4K[4096] = {};
                    uint64_t off = 0u;
                    while (off < alloc_sz) {
                        const size_t n = static_cast<size_t>(
                            std::min<uint64_t>(sizeof(kZeros4K), alloc_sz - off));
                        (void)guest_write(impl, gaddr + off, kZeros4K, n);
                        off += n;
                    }
                    std::lock_guard<std::recursive_mutex> lock(impl->mu);
                    impl->unsafe_guest_allocs.insert(gaddr);
                }
            }
            frame->ret_rax = gaddr;
            frame->ret_xmm0 = 0u;
            frame->ret_flags = 0u;
            return 0;
        } else if (special == IcallSpecialKind::UnsafeFree) {
            const uint64_t gptr = frame->rcx;
            if (gptr != 0u && impl->wire.free_mem) {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                if (impl->unsafe_guest_allocs.erase(gptr) > 0u) {
                    (void)impl->wire.free_mem(impl->wh, gptr);
                }
            }
            frame->ret_rax = 0u;
            frame->ret_flags = 0u;
            return 0;
        } else if (special == IcallSpecialKind::UnsafeMemClear) {
            const uint64_t dst = frame->rcx;
            const int64_t sz = static_cast<int64_t>(frame->rdx);
            if (dst != 0u && sz > 0 && sz <= 256LL * 1024 * 1024) {
                static const uint8_t kZeros4K[4096] = {};
                const uint64_t total = static_cast<uint64_t>(sz);
                uint64_t off = 0u;
                while (off < total) {
                    const size_t n =
                        static_cast<size_t>(std::min<uint64_t>(sizeof(kZeros4K), total - off));
                    (void)guest_write(impl, dst + off, kZeros4K, n);
                    off += n;
                }
            }
            frame->ret_rax = 0u;
            frame->ret_flags = 0u;
            return 0;
        } else if (special == IcallSpecialKind::UnsafeMemSet) {
            const uint64_t dst = frame->rcx;
            const uint8_t val = static_cast<uint8_t>(frame->rdx & 0xFFu);
            const int64_t sz = static_cast<int64_t>(frame->r8);
            if (dst != 0u && sz > 0 && sz <= 256LL * 1024 * 1024) {
                const uint64_t total = static_cast<uint64_t>(sz);
                uint8_t fill[4096];
                const size_t chunk = static_cast<size_t>(std::min<uint64_t>(sizeof(fill), total));
                std::memset(fill, val, chunk);
                uint64_t off = 0u;
                while (off < total) {
                    const size_t n = static_cast<size_t>(std::min<uint64_t>(chunk, total - off));
                    (void)guest_write(impl, dst + off, fill, n);
                    off += n;
                }
            }
            frame->ret_rax = 0u;
            frame->ret_flags = 0u;
            return 0;
        } else if (special == IcallSpecialKind::UnsafeMemCpy ||
                   special == IcallSpecialKind::UnsafeMemMove) {
            const uint64_t dst = frame->rcx;
            const uint64_t src = frame->rdx;
            const int64_t sz = static_cast<int64_t>(frame->r8);
            if (dst != 0u && src != 0u && sz > 0 && sz <= 256LL * 1024 * 1024) {
                if (sz <= 4096) {
                    uint8_t tmp[4096];
                    if (guest_read(impl, src, tmp, static_cast<size_t>(sz))) {
                        (void)guest_write(impl, dst, tmp, static_cast<size_t>(sz));
                    }
                } else {
                    std::vector<uint8_t> tmp(static_cast<size_t>(sz));
                    if (guest_read(impl, src, tmp.data(), tmp.size())) {
                        (void)guest_write(impl, dst, tmp.data(), tmp.size());
                    }
                }
            }
            frame->ret_rax = 0u;
            frame->ret_flags = 0u;
            return 0;
        } else if (special == IcallSpecialKind::UnsafeMemCmp) {
            const uint64_t p1 = frame->rcx;
            const uint64_t p2 = frame->rdx;
            const int64_t sz = static_cast<int64_t>(frame->r8);
            int32_t cmp_res = 0;
            if (p1 != p2 && p1 != 0u && p2 != 0u && sz > 0 && sz <= 256LL * 1024 * 1024) {
                if (sz <= 4096) {
                    uint8_t b1[4096];
                    uint8_t b2[4096];
                    if (guest_read(impl, p1, b1, static_cast<size_t>(sz)) &&
                        guest_read(impl, p2, b2, static_cast<size_t>(sz))) {
                        cmp_res = std::memcmp(b1, b2, static_cast<size_t>(sz));
                    }
                } else {
                    std::vector<uint8_t> b1(static_cast<size_t>(sz));
                    std::vector<uint8_t> b2(static_cast<size_t>(sz));
                    if (guest_read(impl, p1, b1.data(), b1.size()) &&
                        guest_read(impl, p2, b2.data(), b2.size())) {
                        cmp_res = std::memcmp(b1.data(), b2.data(), b1.size());
                    }
                }
            }
            frame->ret_rax = static_cast<uint64_t>(static_cast<int64_t>(cmp_res));
            frame->ret_flags = 0u;
            return 0;
        }
    }

    if (slot->is_fast_reg_only) {
        const size_t n = slot->params.size();
        const uint64_t gps[4] = {frame->rcx, frame->rdx, frame->r8, frame->r9};
        const uint64_t xmms[4] = {frame->xmm0, frame->xmm1, frame->xmm2, frame->xmm3};
        proscenia_value_t argv_fast[4];
        for (size_t i = 0; i < n; ++i) {
            const Win64ParamKind pk = slot->params[i].kind;
            auto& dst = argv_fast[i];
            switch (pk) {
                case Win64ParamKind::Object:
                    dst.kind = PROSCENIA_VAL_OBJECT;
                    dst.as.obj = gps[i];
                    break;
                case Win64ParamKind::Ptr:
                    dst.kind = PROSCENIA_VAL_PTR;
                    dst.as.ptr = translate_guest_ptr_to_host(impl, gps[i]);
                    break;
                case Win64ParamKind::Bool:
                    dst.kind = PROSCENIA_VAL_BOOL;
                    dst.as.b = (gps[i] & 0xFFu) ? 1 : 0;
                    break;
                case Win64ParamKind::I32:
                    dst.kind = PROSCENIA_VAL_I32;
                    dst.as.i32 = static_cast<int32_t>(static_cast<uint32_t>(gps[i]));
                    break;
                case Win64ParamKind::U32:
                    dst.kind = PROSCENIA_VAL_U32;
                    dst.as.u32 = static_cast<uint32_t>(gps[i]);
                    break;
                case Win64ParamKind::I64:
                    dst.kind = PROSCENIA_VAL_I64;
                    dst.as.i64 = static_cast<int64_t>(gps[i]);
                    break;
                case Win64ParamKind::U64:
                    dst.kind = PROSCENIA_VAL_U64;
                    dst.as.u64 = gps[i];
                    break;
                case Win64ParamKind::F32:
                    dst.kind = PROSCENIA_VAL_F32;
                    dst.as.f32 = bits_to_f32(xmms[i]);
                    break;
                case Win64ParamKind::F64:
                    dst.kind = PROSCENIA_VAL_F64;
                    dst.as.f64 = bits_to_f64(xmms[i]);
                    break;
                case Win64ParamKind::Vec2:
                    dst.kind = PROSCENIA_VAL_VEC2;
                    dst.as.v2 = bits_to_vec2(gps[i]);
                    break;
                default:
                    dst.kind = PROSCENIA_VAL_VOID;
                    break;
            }
        }
        proscenia_value_t result{};
        result.kind = PROSCENIA_VAL_VOID;
        const auto prof_host_t0 =
            prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const proscenia_script_status_t st =
            slot->fn(slot->user_data, slot->host, static_cast<uint32_t>(n),
                     (n == 0u) ? nullptr : argv_fast, &result, nullptr);
        const uint64_t prof_host_dt =
            prof ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now() - prof_host_t0)
                                             .count())
                 : 0u;
        if (impl->array_read_guest_data_addr != 0u) flush_dirty_array_cache(impl);
        if (st != PROSCENIA_SCRIPT_OK) result.kind = PROSCENIA_VAL_VOID;
        (void)win64_encode_return(
            slot->ret_kind, 0u, result,
            [impl](std::string_view sv) { return guest_string_new(impl, sv); },
            [impl](void* p) { return translate_host_ptr_to_guest(impl, p); }, nullptr, *frame);
        if (prof) {
            const uint64_t tot_dt = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - prof_ic_t0)
                    .count());
            ++impl->prof_icall_calls;
            impl->prof_icall_total_ns += tot_dt;
            impl->prof_icall_host_ns += prof_host_dt;
            if (impl->stats.method_invokes >= 300000u) {
                ++impl->prof_steady_icall_calls;
                impl->prof_steady_icall_total_ns += tot_dt;
                impl->prof_steady_icall_host_ns += prof_host_dt;
                auto& pe = impl->prof_steady_icalls[slot->signature.c_str()];
                ++pe.count;
                pe.total_ns += tot_dt;
                pe.host_ns += prof_host_dt;
            }
        }
        return 0;
    }

    auto read_fn = [impl](uint64_t addr, void* out, size_t len) {
        return guest_read(impl, addr, out, len);
    };
    auto write_fn = [impl](uint64_t addr, const void* data, size_t len) {
        return guest_write(impl, addr, data, len);
    };

    size_t slot_idx = 0u;
    uint64_t sret_guest_addr = 0u;
    if (win64_ret_uses_sret(slot->ret_kind)) {
        (void)win64_read_slot(*frame, slot_idx++, false, read_fn, sret_guest_addr);
    }

    const size_t n = slot->params.size();
    proscenia_value_t argv_stack[16];
    std::vector<proscenia_value_t> argv_heap;
    proscenia_value_t* argv = argv_stack;
    if (n > 16u) {
        argv_heap.resize(n);
        argv = argv_heap.data();
    }

    // Small stack-allocated pools avoid heap malloc/free on 99%+ of steady-state icalls.
    alignas(16) uint8_t small_bufs[6][64];
    size_t small_buf_used = 0u;
    ByRefWriteback wb_stack[8];
    size_t wb_stack_used = 0u;
    std::vector<ByRefWriteback> wb_heap;
    auto push_wb = [&](const ByRefWriteback& wb) {
        if (wb_stack_used < 8u) {
            wb_stack[wb_stack_used++] = wb;
        } else {
            wb_heap.push_back(wb);
        }
    };
    std::string temp_strings_stack[4];
    size_t temp_strings_used = 0u;
    std::deque<std::string> temp_strings_overflow;
    auto push_temp_string = [&](std::string&& s) -> const std::string& {
        if (temp_strings_used < 4u) {
            temp_strings_stack[temp_strings_used] = std::move(s);
            return temp_strings_stack[temp_strings_used++];
        }
        temp_strings_overflow.push_back(std::move(s));
        return temp_strings_overflow.back();
    };
    std::vector<std::unique_ptr<std::vector<uint8_t>>> temp_bufs;
    std::vector<std::unique_ptr<HostManagedSpanWrapper>> temp_spans;
    std::vector<std::unique_ptr<HostBlittableArrayWrapper>> temp_blits;

    auto alloc_tmp_buf = [&](size_t sz) -> uint8_t* {
        if (sz <= 64u && small_buf_used < 6u) {
            uint8_t* p = small_bufs[small_buf_used++];
            std::memset(p, 0, sz);
            return p;
        }
        auto buf = std::make_unique<std::vector<uint8_t>>(sz, 0u);
        uint8_t* p = buf->data();
        temp_bufs.push_back(std::move(buf));
        return p;
    };

    for (size_t i = 0; i < n; ++i) {
        const auto& pp = slot->params[i];
        auto& dst = argv[i];
        uint64_t raw = 0u;
        (void)win64_read_slot(*frame, slot_idx++, win64_param_uses_xmm(pp.kind), read_fn, raw);

        switch (pp.kind) {
            case Win64ParamKind::Object:
                dst.kind = PROSCENIA_VAL_OBJECT;
                dst.as.obj = raw;
                break;
            case Win64ParamKind::Ptr:
                dst.kind = PROSCENIA_VAL_PTR;
                dst.as.ptr = translate_guest_ptr_to_host(impl, raw);
                break;
            case Win64ParamKind::Bool:
                dst.kind = PROSCENIA_VAL_BOOL;
                dst.as.b = (raw & 0xFFu) ? 1 : 0;
                break;
            case Win64ParamKind::I32:
                dst.kind = PROSCENIA_VAL_I32;
                dst.as.i32 = static_cast<int32_t>(static_cast<uint32_t>(raw));
                break;
            case Win64ParamKind::U32:
                dst.kind = PROSCENIA_VAL_U32;
                dst.as.u32 = static_cast<uint32_t>(raw);
                break;
            case Win64ParamKind::I64:
                dst.kind = PROSCENIA_VAL_I64;
                dst.as.i64 = static_cast<int64_t>(raw);
                break;
            case Win64ParamKind::U64:
                dst.kind = PROSCENIA_VAL_U64;
                dst.as.u64 = raw;
                break;
            case Win64ParamKind::F32:
                dst.kind = PROSCENIA_VAL_F32;
                dst.as.f32 = bits_to_f32(raw);
                break;
            case Win64ParamKind::F64:
                dst.kind = PROSCENIA_VAL_F64;
                dst.as.f64 = bits_to_f64(raw);
                break;
            case Win64ParamKind::String: {
                dst.kind = PROSCENIA_VAL_UTF8_VIEW;
                if (raw != 0u) {
                    std::string s = guest_il2cpp_string_to_utf8(impl, raw);
                    if (std::string hp = from_wire_guest_windows_path(impl->game_root_dir, s);
                        !hp.empty()) {
                        s = std::move(hp);
                    }
                    const std::string& stored = push_temp_string(std::move(s));
                    dst.as.utf8 = {stored.data(), stored.size()};
                } else {
                    dst.as.utf8 = {nullptr, 0u};
                }
                break;
            }
            case Win64ParamKind::Vec2:
                dst.kind = PROSCENIA_VAL_VEC2;
                dst.as.v2 = bits_to_vec2(raw);
                break;
            case Win64ParamKind::Vec3: {
                proscenia_abi_vec3_t v{};
                if (raw != 0u) (void)guest_read_pod(impl, raw, v);
                dst.kind = PROSCENIA_VAL_VEC3;
                dst.as.v3 = v;
                break;
            }
            case Win64ParamKind::Vec4:
            case Win64ParamKind::Quat: {
                proscenia_abi_vec4_t v{};
                if (raw != 0u) (void)guest_read_pod(impl, raw, v);
                dst.kind = (pp.kind == Win64ParamKind::Quat) ? PROSCENIA_VAL_QUAT
                                                             : PROSCENIA_VAL_VEC4;
                dst.as.v4 = v;
                break;
            }
            case Win64ParamKind::StructByVal: {
                const size_t sz = std::clamp<size_t>(pp.byte_size, 1u, 8u);
                uint8_t* p = alloc_tmp_buf(sz);
                std::memcpy(p, &raw, sz);
                dst.kind = PROSCENIA_VAL_PTR;
                dst.as.ptr = p;
                break;
            }
            case Win64ParamKind::StructIndirect: {
                const size_t sz = std::clamp<size_t>(pp.byte_size, 1u, 4096u);
                uint8_t* p = alloc_tmp_buf(sz);
                if (raw != 0u) (void)guest_read(impl, raw, p, sz);
                dst.kind = PROSCENIA_VAL_PTR;
                dst.as.ptr = p;
                break;
            }
            case Win64ParamKind::ByRef: {
                if (raw == 0u) {
                    dst.kind = PROSCENIA_VAL_PTR;
                    dst.as.ptr = nullptr;
                } else {
                    const size_t sz = std::clamp<size_t>(pp.byte_size, 1u, 4096u);
                    uint8_t* p = alloc_tmp_buf(sz);
                    (void)guest_read(impl, raw, p, sz);
                    dst.kind = PROSCENIA_VAL_PTR;
                    dst.as.ptr = p;
                    push_wb(ByRefWriteback{ByRefWriteback::Mode::Raw, raw, p, nullptr, 0u, 0u, 1u,
                                           false, sz});
                }
                break;
            }
            case Win64ParamKind::ByRefSpan: {
                if (raw == 0u) {
                    dst.kind = PROSCENIA_VAL_PTR;
                    dst.as.ptr = nullptr;
                } else {
                    bool in_place = false;
                    const size_t elem_sz =
                        win64_span_elem_size(slot->signature, i, &in_place);
                    GuestManagedSpanWrapper gspan{};
                    (void)guest_read_pod(impl, raw, gspan);
                    auto hspan = std::make_unique<HostManagedSpanWrapper>();
                    hspan->length = gspan.length;
                    void* orig_inner = nullptr;
                    size_t orig_nbytes = 0u;
                    if (gspan.begin != 0u && gspan.length > 0 &&
                        static_cast<uint64_t>(gspan.length) * elem_sz <= 32ULL * 1024 * 1024) {
                        const size_t nbytes = static_cast<size_t>(gspan.length) * elem_sz;
                        auto buf = std::make_unique<std::vector<uint8_t>>(nbytes, 0u);
                        (void)guest_read(impl, gspan.begin, buf->data(), nbytes);
                        // Translate guest C:/... or C:\... paths back to host paths for UTF-16 spans.
                        if (elem_sz == 2u && !in_place && gspan.length >= 3) {
                            const auto* u16 = reinterpret_cast<const uint16_t*>(buf->data());
                            if ((u16[0] == 'C' || u16[0] == 'c' || u16[0] == 'f') &&
                                gspan.length <= 4096) {
                                const std::string utf8 = utf16_to_utf8(u16, gspan.length);
                                if (std::string hp =
                                        from_wire_guest_windows_path(impl->game_root_dir, utf8);
                                    !hp.empty()) {
                                    const std::u16string hu16 = utf8_to_utf16(hp);
                                    buf->resize(hu16.size() * 2u);
                                    if (!hu16.empty()) {
                                        std::memcpy(buf->data(), hu16.data(), buf->size());
                                    }
                                    hspan->length = static_cast<int32_t>(hu16.size());
                                }
                            }
                        }
                        hspan->begin = buf->data();
                        orig_inner = buf->data();
                        orig_nbytes = nbytes;
                        temp_bufs.push_back(std::move(buf));
                    }
                    dst.kind = PROSCENIA_VAL_PTR;
                    dst.as.ptr = hspan.get();
                    push_wb(ByRefWriteback{
                        ByRefWriteback::Mode::Span, raw, hspan.get(), orig_inner, gspan.begin,
                        orig_nbytes, elem_sz, in_place, sizeof(GuestManagedSpanWrapper)});
                    temp_spans.push_back(std::move(hspan));
                }
                break;
            }
            case Win64ParamKind::ByRefBlitArray: {
                if (raw == 0u) {
                    dst.kind = PROSCENIA_VAL_PTR;
                    dst.as.ptr = nullptr;
                } else {
                    bool in_place = false;
                    const size_t elem_sz =
                        win64_blit_array_elem_size(slot->signature, &in_place);
                    GuestBlittableArrayWrapper gw{};
                    (void)guest_read_pod(impl, raw, gw);
                    auto hw = std::make_unique<HostBlittableArrayWrapper>();
                    hw->size = gw.size;
                    hw->update_flags = gw.update_flags;
                    void* orig_inner = nullptr;
                    size_t orig_nbytes = 0u;
                    if (gw.data != 0u && gw.size > 0 &&
                        static_cast<uint64_t>(gw.size) * elem_sz <= 32ULL * 1024 * 1024) {
                        const size_t nbytes = static_cast<size_t>(gw.size) * elem_sz;
                        auto buf = std::make_unique<std::vector<uint8_t>>(nbytes, 0u);
                        (void)guest_read(impl, gw.data, buf->data(), buf->size());
                        hw->data = buf->data();
                        orig_inner = buf->data();
                        orig_nbytes = nbytes;
                        temp_bufs.push_back(std::move(buf));
                    }
                    dst.kind = PROSCENIA_VAL_PTR;
                    dst.as.ptr = hw.get();
                    push_wb(ByRefWriteback{
                        ByRefWriteback::Mode::BlitArray, raw, hw.get(), orig_inner, gw.data,
                        orig_nbytes, elem_sz, in_place, sizeof(GuestBlittableArrayWrapper)});
                    temp_blits.push_back(std::move(hw));
                }
                break;
            }
        }
    }

    // Mirror guest NativeArray/IntPtr buffers for Mesh::InternalSetVertexBufferData and
    // Mesh::InternalSetIndexBufferData so host engine memcpy reads valid host memory.
    if (special == IcallSpecialKind::MeshSetVertexBufferData && n >= 7u &&
        argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr != nullptr &&
        argv[3].kind == PROSCENIA_VAL_I32 && argv[5].kind == PROSCENIA_VAL_I32 &&
        argv[6].kind == PROSCENIA_VAL_I32) {
        const int64_t data_start = argv[3].as.i32;
        const int64_t count = argv[5].as.i32;
        const int64_t elem_sz = argv[6].as.i32;
        if (data_start >= 0 && count > 0 && elem_sz > 0) {
            const uint64_t total_bytes =
                static_cast<uint64_t>(data_start + count) * static_cast<uint64_t>(elem_sz);
            if (total_bytes > 0u && total_bytes <= 64ULL * 1024 * 1024) {
                const uint64_t gptr =
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(argv[2].as.ptr));
                auto buf = std::make_unique<std::vector<uint8_t>>(static_cast<size_t>(total_bytes),
                                                                  0u);
                if (guest_read(impl, gptr, buf->data(), buf->size())) {
                    argv[2].as.ptr = buf->data();
                    temp_bufs.push_back(std::move(buf));
                }
            }
        }
    } else if (special == IcallSpecialKind::MeshSetIndexBufferData && n >= 6u &&
               argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr != nullptr &&
               argv[2].kind == PROSCENIA_VAL_I32 && argv[4].kind == PROSCENIA_VAL_I32 &&
               argv[5].kind == PROSCENIA_VAL_I32) {
        const int64_t data_start = argv[2].as.i32;
        const int64_t count = argv[4].as.i32;
        const int64_t elem_sz = argv[5].as.i32;
        if (data_start >= 0 && count > 0 && elem_sz > 0) {
            const uint64_t total_bytes =
                static_cast<uint64_t>(data_start + count) * static_cast<uint64_t>(elem_sz);
            if (total_bytes > 0u && total_bytes <= 64ULL * 1024 * 1024) {
                const uint64_t gptr =
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(argv[1].as.ptr));
                auto buf = std::make_unique<std::vector<uint8_t>>(static_cast<size_t>(total_bytes),
                                                                  0u);
                if (guest_read(impl, gptr, buf->data(), buf->size())) {
                    argv[1].as.ptr = buf->data();
                    temp_bufs.push_back(std::move(buf));
                }
            }
        }
    }

    // Intercept GetComponentFastPath[_Injected](..., IntPtr oneFurtherThanResultValue):
    // Unity passes the guest stack address immediately following the result Il2CppObject* slot,
    // and the engine icall writes the result handle to ((uint64_t*)arg)[-1].
    uint64_t fastpath_guest_slot_addr = 0u;
    uint64_t fastpath_host_pair[2] = {0u, 0u};
    if (special == IcallSpecialKind::GetComponentFastPath && n >= 3u &&
        argv[2].kind == PROSCENIA_VAL_PTR && argv[2].as.ptr != nullptr) {
        const uint64_t g_one_past =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(argv[2].as.ptr));
        if (g_one_past >= 8u) {
            fastpath_guest_slot_addr = g_one_past - 8u;
            (void)guest_read_pod(impl, fastpath_guest_slot_addr, fastpath_host_pair[0]);
            argv[2].as.ptr = &fastpath_host_pair[1];
        }
    }

    // Translate guest proxy pointer back to host NativeJobReflData* inside JobScheduleParameters
    // for JobsUtility::Schedule[_Injected] and ScheduleParallelFor[_Injected], and restore the
    // guest proxy pointer before writeback so raw host pointers never leak into guest memory.
    struct JobParamFixup {
        void* buf = nullptr;
        size_t word_idx = 0u;
        uint64_t orig_guest = 0u;
    };
    JobParamFixup job_fixups[2];
    size_t job_fixup_cnt = 0u;
    if (special == IcallSpecialKind::JobsSchedule && n >= 1u &&
        argv[0].kind == PROSCENIA_VAL_PTR && argv[0].as.ptr != nullptr && wb_stack_used > 0u &&
        wb_stack[0].byte_size >= 32u) {
        auto* words = static_cast<uint64_t*>(argv[0].as.ptr);
        const size_t nwords = wb_stack[0].byte_size / sizeof(uint64_t);
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        for (size_t wi : {size_t{1u}, size_t{3u}}) {
            if (wi < nwords && words[wi] != 0u) {
                if (auto it = impl->guest_to_host_ptr.find(words[wi]);
                    it != impl->guest_to_host_ptr.end()) {
                    job_fixups[job_fixup_cnt++] = JobParamFixup{argv[0].as.ptr, wi, words[wi]};
                    words[wi] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(it->second));
                }
            }
        }
    }

    proscenia_value_t result{};
    result.kind = PROSCENIA_VAL_VOID;
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    const auto prof_host_t0 =
        prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const proscenia_script_status_t st =
        slot->fn(slot->user_data, slot->host, static_cast<uint32_t>(n),
                 (n == 0u) ? nullptr : argv, &result, &err);
    const uint64_t prof_host_dt =
        prof ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - prof_host_t0)
                                         .count())
             : 0u;

    for (size_t fi = 0; fi < job_fixup_cnt; ++fi) {
        static_cast<uint64_t*>(job_fixups[fi].buf)[job_fixups[fi].word_idx] =
            job_fixups[fi].orig_guest;
    }

    if (fastpath_guest_slot_addr != 0u) {
        (void)guest_write_pod(impl, fastpath_guest_slot_addr, fastpath_host_pair[0]);
    }
    flush_dirty_array_cache(impl);

    const bool is_app_guest_path_icall = (special == IcallSpecialKind::AppGuestPath);
    auto maybe_rewrite_guest_path = [&](std::string_view host_utf8) -> std::string {
        if (!is_app_guest_path_icall || host_utf8.empty()) return {};
        std::string wp = to_wire_guest_windows_path(impl->game_root_dir, fs::path(host_utf8));
        if (wp.empty()) return {};
        // Unity on Windows returns forward-slash drive paths (e.g. "C:/Game_Data/StreamingAssets").
        for (char& ch : wp) {
            if (ch == '\\') ch = '/';
        }
        return wp;
    };

    auto apply_writeback = [&](const ByRefWriteback& wb) {
        if (wb.guest_addr == 0u || !wb.host_ptr) return;
        if (wb.mode == ByRefWriteback::Mode::Raw) {
            (void)guest_write(impl, wb.guest_addr, wb.host_ptr, wb.byte_size);
        } else if (wb.mode == ByRefWriteback::Mode::Span) {
            const auto* hspan = static_cast<const HostManagedSpanWrapper*>(wb.host_ptr);
            if (hspan->begin != wb.orig_inner_ptr) {
                GuestManagedSpanWrapper gspan{};
                std::u16string rewritten_u16;
                const void* src_ptr = hspan->begin;
                int32_t out_len = hspan->length;
                if (is_app_guest_path_icall && src_ptr != nullptr && out_len > 0) {
                    const std::string host_utf8 =
                        utf16_to_utf8(static_cast<const uint16_t*>(src_ptr), out_len);
                    const std::string gp = maybe_rewrite_guest_path(host_utf8);
                    if (!gp.empty()) {
                        rewritten_u16 = utf8_to_utf16(gp);
                        src_ptr = rewritten_u16.data();
                        out_len = static_cast<int32_t>(rewritten_u16.size());
                    }
                }
                gspan.length = out_len;
                if (src_ptr != nullptr) {
                    if (out_len > 0) {
                        const size_t nbytes = static_cast<size_t>(out_len) * wb.elem_size;
                        const uint64_t gbuf = impl->wire.alloc(impl->wh, nbytes);
                        if (gbuf != 0u && guest_write(impl, gbuf, src_ptr, nbytes)) {
                            gspan.begin = gbuf;
                            track_span_guest_alloc(impl, gbuf, nbytes, true);
                        } else if (gbuf != 0u && impl->wire.free_mem) {
                            (void)impl->wire.free_mem(impl->wh, gbuf);
                        }
                    } else if (wb.elem_size == 2u) {
                        // Preserve non-null empty string semantics for Unity's OutStringMarshaller
                        // (begin != null && length == 0 -> string.Empty; begin == null -> null).
                        const uint16_t nul = 0u;
                        const uint64_t gbuf = impl->wire.alloc(impl->wh, sizeof(nul));
                        if (gbuf != 0u && guest_write_pod(impl, gbuf, nul)) {
                            gspan.begin = gbuf;
                            track_span_guest_alloc(impl, gbuf, sizeof(nul), true);
                        } else if (gbuf != 0u && impl->wire.free_mem) {
                            (void)impl->wire.free_mem(impl->wh, gbuf);
                        }
                    }
                }
                (void)guest_write_pod(impl, wb.guest_addr, gspan);
            } else if (wb.in_place_writeback && wb.orig_guest_begin != 0u &&
                       wb.orig_inner_ptr != nullptr && wb.orig_nbytes > 0u) {
                (void)guest_write(impl, wb.orig_guest_begin, wb.orig_inner_ptr, wb.orig_nbytes);
            }
        } else if (wb.mode == ByRefWriteback::Mode::BlitArray) {
            const auto* hw = static_cast<const HostBlittableArrayWrapper*>(wb.host_ptr);
            if (hw->data != wb.orig_inner_ptr || hw->update_flags != 0) {
                GuestBlittableArrayWrapper gw{};
                gw.size = hw->size;
                gw.update_flags = hw->update_flags;
                if (hw->data != nullptr && hw->size > 0) {
                    const size_t nbytes = static_cast<size_t>(hw->size) * wb.elem_size;
                    const uint64_t gbuf = impl->wire.alloc(impl->wh, nbytes);
                    if (gbuf != 0u && guest_write(impl, gbuf, hw->data, nbytes)) {
                        gw.data = gbuf;
                        track_span_guest_alloc(impl, gbuf, nbytes, hw->update_flags != 0);
                    } else if (gbuf != 0u && impl->wire.free_mem) {
                        (void)impl->wire.free_mem(impl->wh, gbuf);
                    }
                }
                (void)guest_write_pod(impl, wb.guest_addr, gw);
            } else if (wb.in_place_writeback && wb.orig_guest_begin != 0u &&
                       wb.orig_inner_ptr != nullptr && wb.orig_nbytes > 0u) {
                (void)guest_write(impl, wb.orig_guest_begin, wb.orig_inner_ptr, wb.orig_nbytes);
            }
        }
    };
    for (size_t wi = 0; wi < wb_stack_used; ++wi) apply_writeback(wb_stack[wi]);
    for (const auto& wb : wb_heap) apply_writeback(wb);

    if (st != PROSCENIA_SCRIPT_OK) {
        result.kind = PROSCENIA_VAL_VOID;
    }

    std::string rewritten_ret_str;
    if (is_app_guest_path_icall && result.kind == PROSCENIA_VAL_UTF8_VIEW &&
        result.as.utf8.data != nullptr) {
        rewritten_ret_str =
            maybe_rewrite_guest_path(std::string_view(result.as.utf8.data, result.as.utf8.length));
        if (!rewritten_ret_str.empty()) {
            result.as.utf8 = {rewritten_ret_str.data(), rewritten_ret_str.size()};
        }
    }

    // Mirror JobsUtility::CreateJobReflectionData host pointer into a 16-byte guest proxy so
    // guest job/reflection code never dereferences a raw host pointer.
    if (special == IcallSpecialKind::CreateJobReflectionData &&
        result.kind == PROSCENIA_VAL_PTR && result.as.ptr != nullptr) {
        (void)map_cached_ptr_to_guest(impl, result.as.ptr);
    }

    (void)win64_encode_return(
        slot->ret_kind, sret_guest_addr, result,
        [impl](std::string_view sv) { return guest_string_new(impl, sv); },
        [impl](void* p) { return translate_host_ptr_to_guest(impl, p); }, write_fn, *frame);
    if (prof) {
        const uint64_t tot_dt = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - prof_ic_t0)
                .count());
        ++impl->prof_icall_calls;
        impl->prof_icall_total_ns += tot_dt;
        impl->prof_icall_host_ns += prof_host_dt;
        if (impl->stats.method_invokes >= 300000u) {
            ++impl->prof_steady_icall_calls;
            impl->prof_steady_icall_total_ns += tot_dt;
            impl->prof_steady_icall_host_ns += prof_host_dt;
            auto& pe = impl->prof_steady_icalls[slot->signature.c_str()];
            ++pe.count;
            pe.total_ns += tot_dt;
            pe.host_ns += prof_host_dt;
        }
    }
    return 0;
}

int32_t il2cpp_log_trampoline_cb(WireDllHost* /*wh*/, void* user_data,
                                 wire_dllhost_call_frame_t* frame) {
    auto* impl = static_cast<Il2CppWireImpl*>(user_data);
    if (impl && frame && frame->rcx != 0u) {
        const std::string msg = guest_read_cstr(impl, frame->rcx, 4096u);
        if (!msg.empty()) {
            if (impl->log_fn) {
                impl->log_fn(1, msg.c_str(), impl->log_user_data);
            } else {
                std::fprintf(stderr, "[IL2CPP-WIRE] %s\n", msg.c_str());
            }
        }
    }
    if (frame) {
        frame->ret_rax = 0u;
        frame->ret_flags = 0u;
    }
    return 0;
}

int32_t il2cpp_find_plugin_trampoline_cb(WireDllHost* /*wh*/, void* user_data,
                                         wire_dllhost_call_frame_t* frame) {
    auto* impl = static_cast<Il2CppWireImpl*>(user_data);
    if (!frame) return 0;
    frame->ret_rax = frame->rcx;
    frame->ret_flags = 0u;
    if (!impl || frame->rcx == 0u || impl->plugins_dir.empty()) return 0;

    const std::string name = guest_read_wstr_utf8(impl, frame->rcx, 512u);
    if (name.empty()) return 0;

    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    if (auto it = impl->plugin_guest_wstr_cache.find(name);
        it != impl->plugin_guest_wstr_cache.end()) {
        frame->ret_rax = it->second;
        return 0;
    }

    const fs::path pdir(impl->plugins_dir);
    std::error_code ec;
    const std::vector<fs::path> candidates = {
        pdir / "x86_64" / (name + ".dll"),
        pdir / "x86_64" / name,
        pdir / (name + ".dll"),
        pdir / name,
    };
    for (const auto& c : candidates) {
        if (!fs::is_regular_file(c, ec)) continue;
        const std::string win_path = to_wire_guest_windows_path(impl->game_root_dir, c);
        if (win_path.empty()) continue;
        const std::u16string u16 = utf8_to_utf16(win_path);
        const size_t nbytes = (u16.size() + 1u) * sizeof(uint16_t);
        const uint64_t gbuf = impl->wire.alloc(impl->wh, nbytes);
        if (gbuf != 0u) {
            std::vector<uint16_t> nul_term(u16.begin(), u16.end());
            nul_term.push_back(0u);
            if (guest_write(impl, gbuf, nul_term.data(), nbytes)) {
                impl->plugin_guest_wstr_cache.emplace(name, gbuf);
                frame->ret_rax = gbuf;
                return 0;
            }
            (void)impl->wire.free_mem(impl->wh, gbuf);
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Discovery & loading of libwire_dllhost + GameAssembly.dll exports
// ---------------------------------------------------------------------------

std::vector<std::string> candidate_wire_lib_paths() {
    std::vector<std::string> out;
    {
        std::lock_guard<std::mutex> lock(g_lib_override_mu);
        if (!g_lib_path_override.empty()) {
            out.push_back(g_lib_path_override);
        }
    }
    if (const char* env = std::getenv("PROSCENIA_WIRE_DLLHOST_LIB"); env && env[0] != '\0') {
        out.emplace_back(env);
    }
#if defined(PROSCENIA_WIRE_DLLHOST_DEFAULT_PATH)
    if (PROSCENIA_WIRE_DLLHOST_DEFAULT_PATH[0] != '\0') {
        out.emplace_back(PROSCENIA_WIRE_DLLHOST_DEFAULT_PATH);
    }
#endif
#if defined(__APPLE__)
    out.emplace_back("libwire_dllhost.dylib");
    out.emplace_back("./libwire_dllhost.dylib");
#else
    out.emplace_back("libwire_dllhost.so");
    out.emplace_back("./libwire_dllhost.so");
#endif
    return out;
}

bool load_wire_dllhost_library(Il2CppWireImpl* impl, proscenia_error_buf_t* out_err) {
#if defined(_WIN32)
    (void)impl;
    set_err(out_err, "il2cpp-wire dynamic dlopen host is not implemented on Windows");
    return false;
#else
    const auto cands = candidate_wire_lib_paths();
    std::string last_err;
    void* lib = nullptr;
    for (const auto& p : cands) {
        lib = ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (lib) break;
        const char* de = ::dlerror();
        last_err = p + ": " + (de ? de : "dlopen failed");
    }
    if (!lib) {
        set_err(out_err, std::string("failed to dlopen libwire_dllhost (set "
                                     "PROSCENIA_WIRE_DLLHOST_LIB or --wire-lib): ") +
                             last_err);
        return false;
    }

    proscenia_wire_dllhost_api_t api{};
    const bool req_ok =
        load_dl_sym(lib, "wire_dllhost_abi_version", api.abi_version) &&
        load_dl_sym(lib, "wire_dllhost_load", api.load) &&
        load_dl_sym(lib, "wire_dllhost_destroy", api.destroy) &&
        load_dl_sym(lib, "wire_dllhost_find_export", api.find_export) &&
        load_dl_sym(lib, "wire_dllhost_alloc", api.alloc) &&
        load_dl_sym(lib, "wire_dllhost_free", api.free_mem) &&
        load_dl_sym(lib, "wire_dllhost_write", api.write_mem) &&
        load_dl_sym(lib, "wire_dllhost_read", api.read_mem) &&
        load_dl_sym(lib, "wire_dllhost_call_ex", api.call_ex) &&
        load_dl_sym(lib, "wire_dllhost_retired_instructions", api.retired_instructions);

    // Additive optional callback & JIT control symbols (v1+).
    (void)load_dl_sym(lib, "wire_dllhost_register_callback", api.register_callback);
    (void)load_dl_sym(lib, "wire_dllhost_unregister_callback", api.unregister_callback);
    (void)load_dl_sym(lib, "wire_dllhost_set_jit_enabled", api.set_jit_enabled);

    if (!req_ok) {
        ::dlclose(lib);
        set_err(out_err, "libwire_dllhost missing required v1 C ABI symbols");
        return false;
    }
    if (api.abi_version() != PROSCENIA_WIRE_DLLHOST_ABI_VERSION) {
        ::dlclose(lib);
        set_err(out_err, "libwire_dllhost ABI version mismatch");
        return false;
    }
    impl->wire_dl = lib;
    impl->wire = api;
    return true;
#endif
}

std::string resolve_win64_game_assembly_path(const proscenia_script_host_config_t* cfg) {
    std::error_code ec;
    if (cfg->bcl_dir_utf8 && cfg->bcl_dir_utf8[0] != '\0') {
        const fs::path p(cfg->bcl_dir_utf8);
        if (fs::is_regular_file(p, ec)) return p.string();
    }
    auto find_in_dir = [&](const fs::path& dir) -> std::string {
        if (dir.empty() || !fs::is_directory(dir, ec)) return {};
        const fs::path exact = dir / "GameAssembly.dll";
        if (fs::is_regular_file(exact, ec)) return exact.string();
        for (const auto& ent : fs::directory_iterator(dir, ec)) {
            if (ec) break;
            if (ent.is_regular_file() &&
                equals_ci(ent.path().filename().string(), "GameAssembly.dll")) {
                return ent.path().string();
            }
        }
        return {};
    };
    if (cfg->game_data_utf8 && cfg->game_data_utf8[0] != '\0') {
        const fs::path dd(cfg->game_data_utf8);
        if (auto p = find_in_dir(dd.parent_path()); !p.empty()) return p;
        if (auto p = find_in_dir(dd); !p.empty()) return p;
    }
    if (cfg->managed_dir_utf8 && cfg->managed_dir_utf8[0] != '\0') {
        const fs::path md(cfg->managed_dir_utf8);
        if (auto p = find_in_dir(md.parent_path().parent_path()); !p.empty()) return p;
    }
    return {};
}

bool resolve_il2cpp_exports(Il2CppWireImpl* impl, proscenia_error_buf_t* out_err) {
    auto& e = impl->exp;
    auto find_exp = [&](const char* name) -> uint64_t {
        return impl->wire.find_export(impl->wh, name);
    };
#define REQ_EXP(field, sym)                                                                    \
    e.field = find_exp(sym);                                                                   \
    if (e.field == 0u) {                                                                       \
        set_err(out_err, std::string("missing required GameAssembly.dll export: ") + sym);     \
        return false;                                                                          \
    }
#define OPT_EXP(field, sym) e.field = find_exp(sym)

    REQ_EXP(init, "il2cpp_init");
    REQ_EXP(shutdown, "il2cpp_shutdown");
    REQ_EXP(set_data_dir, "il2cpp_set_data_dir");
    OPT_EXP(set_config_dir, "il2cpp_set_config_dir");
    OPT_EXP(set_temp_dir, "il2cpp_set_temp_dir");
    OPT_EXP(set_commandline_arguments, "il2cpp_set_commandline_arguments");
    OPT_EXP(register_log_callback, "il2cpp_register_log_callback");
    OPT_EXP(set_find_plugin_callback, "il2cpp_set_find_plugin_callback");

    REQ_EXP(add_internal_call, "il2cpp_add_internal_call");
    OPT_EXP(resolve_icall, "il2cpp_resolve_icall");

    REQ_EXP(domain_get, "il2cpp_domain_get");
    REQ_EXP(domain_get_assemblies, "il2cpp_domain_get_assemblies");
    REQ_EXP(assembly_get_image, "il2cpp_assembly_get_image");
    REQ_EXP(get_corlib, "il2cpp_get_corlib");
    REQ_EXP(image_get_name, "il2cpp_image_get_name");

    REQ_EXP(class_from_name, "il2cpp_class_from_name");
    REQ_EXP(class_from_il2cpp_type, "il2cpp_class_from_il2cpp_type");
    REQ_EXP(class_from_system_type, "il2cpp_class_from_system_type");
    REQ_EXP(class_get_nested_types, "il2cpp_class_get_nested_types");
    REQ_EXP(class_get_methods, "il2cpp_class_get_methods");
    REQ_EXP(class_get_method_from_name, "il2cpp_class_get_method_from_name");
    REQ_EXP(class_get_fields, "il2cpp_class_get_fields");
    REQ_EXP(class_get_field_from_name, "il2cpp_class_get_field_from_name");
    REQ_EXP(class_get_parent, "il2cpp_class_get_parent");
    REQ_EXP(class_get_name, "il2cpp_class_get_name");
    REQ_EXP(class_get_namespace, "il2cpp_class_get_namespace");
    REQ_EXP(class_is_valuetype, "il2cpp_class_is_valuetype");
    REQ_EXP(class_is_enum, "il2cpp_class_is_enum");
    OPT_EXP(class_is_interface, "il2cpp_class_is_interface");
    OPT_EXP(class_get_flags, "il2cpp_class_get_flags");
    REQ_EXP(class_is_assignable_from, "il2cpp_class_is_assignable_from");
    REQ_EXP(class_enum_basetype, "il2cpp_class_enum_basetype");
    REQ_EXP(class_get_element_class, "il2cpp_class_get_element_class");
    REQ_EXP(class_instance_size, "il2cpp_class_instance_size");
    REQ_EXP(class_value_size, "il2cpp_class_value_size");
    REQ_EXP(class_get_type, "il2cpp_class_get_type");
    OPT_EXP(runtime_class_init, "il2cpp_runtime_class_init");

    REQ_EXP(method_get_name, "il2cpp_method_get_name");
    REQ_EXP(method_get_param_count, "il2cpp_method_get_param_count");
    REQ_EXP(method_get_param, "il2cpp_method_get_param");
    REQ_EXP(method_get_return_type, "il2cpp_method_get_return_type");
    REQ_EXP(method_is_instance, "il2cpp_method_is_instance");
    REQ_EXP(method_get_flags, "il2cpp_method_get_flags");
    REQ_EXP(method_get_class, "il2cpp_method_get_class");

    REQ_EXP(field_get_name, "il2cpp_field_get_name");
    REQ_EXP(field_get_flags, "il2cpp_field_get_flags");
    REQ_EXP(field_get_offset, "il2cpp_field_get_offset");
    REQ_EXP(field_get_type, "il2cpp_field_get_type");
    REQ_EXP(field_get_value, "il2cpp_field_get_value");
    REQ_EXP(field_set_value, "il2cpp_field_set_value");
    REQ_EXP(field_set_value_object, "il2cpp_field_set_value_object");
    OPT_EXP(field_has_attribute, "il2cpp_field_has_attribute");

    REQ_EXP(type_get_type, "il2cpp_type_get_type");
    REQ_EXP(type_is_byref, "il2cpp_type_is_byref");
    REQ_EXP(type_get_class_or_element_class, "il2cpp_type_get_class_or_element_class");
    OPT_EXP(type_get_name, "il2cpp_type_get_name");
    OPT_EXP(type_get_object, "il2cpp_type_get_object");

    REQ_EXP(object_new, "il2cpp_object_new");
    REQ_EXP(object_get_class, "il2cpp_object_get_class");
    REQ_EXP(object_unbox, "il2cpp_object_unbox");
    REQ_EXP(value_box, "il2cpp_value_box");
    REQ_EXP(object_header_size, "il2cpp_object_header_size");
    REQ_EXP(array_object_header_size, "il2cpp_array_object_header_size");

    REQ_EXP(runtime_invoke, "il2cpp_runtime_invoke");
    OPT_EXP(runtime_object_init_exception, "il2cpp_runtime_object_init_exception");

    REQ_EXP(string_new_len, "il2cpp_string_new_len");
    REQ_EXP(string_chars, "il2cpp_string_chars");
    REQ_EXP(string_length, "il2cpp_string_length");

    REQ_EXP(array_new, "il2cpp_array_new");
    REQ_EXP(array_length, "il2cpp_array_length");
    REQ_EXP(array_element_size, "il2cpp_array_element_size");

    REQ_EXP(gchandle_new, "il2cpp_gchandle_new");
    REQ_EXP(gchandle_new_weakref, "il2cpp_gchandle_new_weakref");
    REQ_EXP(gchandle_get_target, "il2cpp_gchandle_get_target");
    REQ_EXP(gchandle_free, "il2cpp_gchandle_free");
    REQ_EXP(gc_collect, "il2cpp_gc_collect");
    OPT_EXP(gc_wbarrier_set_field, "il2cpp_gc_wbarrier_set_field");
    OPT_EXP(gc_get_used_size, "il2cpp_gc_get_used_size");
    OPT_EXP(gc_alloc_fixed, "il2cpp_gc_alloc_fixed");
    OPT_EXP(gc_free_fixed, "il2cpp_gc_free_fixed");

    OPT_EXP(format_exception, "il2cpp_format_exception");
    OPT_EXP(format_stack_trace, "il2cpp_format_stack_trace");
    OPT_EXP(raise_exception, "il2cpp_raise_exception");
    OPT_EXP(exception_from_name_msg, "il2cpp_exception_from_name_msg");

    OPT_EXP(thread_attach, "il2cpp_thread_attach");
    OPT_EXP(thread_detach, "il2cpp_thread_detach");
    OPT_EXP(thread_current, "il2cpp_thread_current");
    OPT_EXP(free_mem, "il2cpp_free");

#undef REQ_EXP
#undef OPT_EXP
    return true;
}

void format_guest_exception(Il2CppWireImpl* impl, uint64_t exc_addr, const char* prefix,
                            proscenia_error_buf_t* out_err) {
    if (!out_err || !out_err->data || out_err->capacity == 0u) return;
    if (!impl || exc_addr == 0u) {
        set_err(out_err, prefix ? prefix : "il2cpp-wire exception");
        return;
    }

    // Try Exception.ToString() first so InnerException chains and stack traces are included.
    if (impl->exp.object_get_class != 0u && impl->exp.class_get_method_from_name != 0u &&
        impl->exp.runtime_invoke != 0u && impl->exp.string_chars != 0u &&
        impl->exp.string_length != 0u) {
        static thread_local bool in_to_string = false;
        if (!in_to_string) {
            in_to_string = true;
            const uint64_t ecls = gcall1(impl, impl->exp.object_get_class, exc_addr);
            uint64_t m_ts = 0u;
            GuestAlloc g_tostr = guest_alloc_cstr(impl, "ToString");
            if (g_tostr) {
                for (uint64_t c = ecls; c != 0u && m_ts == 0u; c = cached_class_parent(impl, c)) {
                    m_ts = gcall3(impl, impl->exp.class_get_method_from_name, c, g_tostr.addr, 0u);
                }
            }
            if (m_ts != 0u) {
                GuestAlloc g_exc2(impl, 8u);
                if (g_exc2) {
                    const uint64_t zero = 0u;
                    (void)guest_write_pod(impl, g_exc2.addr, zero);
                    uint64_t s_obj = 0u;
                    const uint64_t args[4] = {m_ts, exc_addr, 0u, g_exc2.addr};
                    if (call_guest_ex(impl, impl->exp.runtime_invoke, args, 4u, &s_obj)) {
                        uint64_t exc2 = 0u;
                        (void)guest_read_pod(impl, g_exc2.addr, exc2);
                        if (exc2 == 0u && s_obj != 0u) {
                            const std::string detail = guest_il2cpp_string_to_utf8(impl, s_obj);
                            in_to_string = false;
                            if (!detail.empty()) {
                                std::string extra;
                                if (detail.find("  at ") == std::string::npos &&
                                    impl->exp.format_stack_trace != 0u) {
                                    GuestAlloc g_st(impl, 1024u);
                                    if (g_st) {
                                        const uint8_t z = 0u;
                                        (void)guest_write(impl, g_st.addr, &z, 1u);
                                        (void)gcall3(impl, impl->exp.format_stack_trace, exc_addr,
                                                     g_st.addr, 1024u);
                                        const std::string st =
                                            guest_read_cstr(impl, g_st.addr, 1024u);
                                        if (!st.empty()) {
                                            extra += "\n[stack] " + st;
                                        }
                                    }
                                }
                                if (impl->exp.field_get_offset != 0u) {
                                    uint64_t f_inner =
                                        find_field_recursive(impl, ecls, "_innerException");
                                    if (f_inner == 0u) {
                                        f_inner = find_field_recursive(impl, ecls, "inner_ex");
                                    }
                                    if (f_inner != 0u) {
                                        uint64_t inner = 0u;
                                        const uint64_t off =
                                            gcall1(impl, impl->exp.field_get_offset, f_inner);
                                        if (guest_read_pod(impl, exc_addr + off, inner) &&
                                            inner != 0u && inner != exc_addr) {
                                            if (impl->exp.format_stack_trace != 0u) {
                                                GuestAlloc g_ist(impl, 1024u);
                                                if (g_ist) {
                                                    const uint8_t z = 0u;
                                                    (void)guest_write(impl, g_ist.addr, &z, 1u);
                                                    (void)gcall3(impl, impl->exp.format_stack_trace,
                                                                 inner, g_ist.addr, 1024u);
                                                    const std::string ist =
                                                        guest_read_cstr(impl, g_ist.addr, 1024u);
                                                    if (!ist.empty()) {
                                                        extra += "\n[inner_trace] " + ist;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                                std::snprintf(out_err->data, out_err->capacity, "%s: %s%s",
                                              prefix ? prefix : "il2cpp-wire exception",
                                              detail.c_str(), extra.c_str());
                                return;
                            }
                        }
                    }
                }
            }
            in_to_string = false;
        }
    }

    // Fallback: format exception + stack trace and walk inner_ex / _innerException chain.
    std::string combined;
    uint64_t cur = exc_addr;
    for (int depth = 0; cur != 0u && depth < 8; ++depth) {
        std::string msg;
        std::string st;
        if (impl->exp.format_exception != 0u) {
            GuestAlloc g_msg(impl, 1024u);
            if (g_msg) {
                const uint8_t zero = 0u;
                (void)guest_write(impl, g_msg.addr, &zero, 1u);
                (void)gcall3(impl, impl->exp.format_exception, cur, g_msg.addr, 1024u);
                msg = guest_read_cstr(impl, g_msg.addr, 1024u);
            }
        }
        if (impl->exp.format_stack_trace != 0u) {
            GuestAlloc g_st(impl, 1024u);
            if (g_st) {
                const uint8_t zero = 0u;
                (void)guest_write(impl, g_st.addr, &zero, 1u);
                (void)gcall3(impl, impl->exp.format_stack_trace, cur, g_st.addr, 1024u);
                st = guest_read_cstr(impl, g_st.addr, 1024u);
            }
        }
        if (depth > 0) combined += "\n ---> ";
        combined += msg.empty() ? "(no message)" : msg;
        if (!st.empty()) {
            combined += "\n";
            combined += st;
        }
        uint64_t next = 0u;
        if (impl->exp.object_get_class != 0u && impl->exp.field_get_offset != 0u) {
            const uint64_t ecls = gcall1(impl, impl->exp.object_get_class, cur);
            uint64_t f_inner = find_field_recursive(impl, ecls, "_innerException");
            if (f_inner == 0u) f_inner = find_field_recursive(impl, ecls, "inner_ex");
            if (f_inner != 0u) {
                const uint64_t off = gcall1(impl, impl->exp.field_get_offset, f_inner);
                (void)guest_read_pod(impl, cur + off, next);
            }
        }
        if (next == cur) break;
        cur = next;
    }
    std::snprintf(out_err->data, out_err->capacity, "%s: %s",
                  prefix ? prefix : "il2cpp-wire exception",
                  combined.empty() ? "(no message)" : combined.c_str());
}

void cleanup_wire_host(Il2CppWireImpl* impl) {
    if (!impl) return;
    constexpr uint64_t kShutdownBudget = 20000000ULL;
    if (impl->initialized && impl->wh) {
        if (impl->exp.gchandle_free != 0u) {
            for (const auto& hs : impl->host_strong_slots) {
                if (hs.alive && hs.real_gchandle != 0u) {
                    const uint64_t a[1] = {hs.real_gchandle};
                    (void)call_guest_ex(impl, impl->exp.gchandle_free, a, 1u, nullptr, nullptr, 0u,
                                        nullptr, nullptr, kShutdownBudget);
                }
            }
            for (uint64_t gh : impl->pinned_system_type_handles) {
                if (gh != 0u) {
                    const uint64_t a[1] = {gh};
                    (void)call_guest_ex(impl, impl->exp.gchandle_free, a, 1u, nullptr, nullptr, 0u,
                                        nullptr, nullptr, kShutdownBudget);
                }
            }
        }
        impl->pinned_system_type_handles.clear();
        impl->system_type_class_cache.clear();
        if (impl->exp.gchandle_free != 0u) {
            for (uint64_t pin : impl->host_strong_slab_pins) {
                if (pin != 0u) {
                    const uint64_t a[1] = {pin};
                    (void)call_guest_ex(impl, impl->exp.gchandle_free, a, 1u, nullptr, nullptr, 0u,
                                        nullptr, nullptr, kShutdownBudget);
                }
            }
            if (impl->pin_stack_gchandle != 0u) {
                const uint64_t a[1] = {impl->pin_stack_gchandle};
                (void)call_guest_ex(impl, impl->exp.gchandle_free, a, 1u, nullptr, nullptr, 0u,
                                    nullptr, nullptr, kShutdownBudget);
            }
        }
        impl->host_strong_slab_pins.clear();
        impl->pin_stack_gchandle = 0u;
        impl->pin_stack_obj = 0u;
        impl->pin_stack_data = 0u;
        impl->host_strong_slab_objs.clear();
        impl->host_strong_slabs.clear();
        impl->host_strong_slots.clear();
        impl->host_strong_free.clear();
        impl->host_strong_pool_enabled = false;
        impl->pin_stack_depth = 0u;
        impl->empty_guest_string = 0u;
        if (impl->root_ring_is_fixed && impl->root_ring_data != 0u &&
            impl->exp.gc_free_fixed != 0u) {
            const uint64_t a[1] = {impl->root_ring_data};
            (void)call_guest_ex(impl, impl->exp.gc_free_fixed, a, 1u, nullptr, nullptr, 0u,
                                nullptr, nullptr, kShutdownBudget);
        } else if (impl->root_ring_gchandle != 0u && impl->exp.gchandle_free != 0u) {
            const uint64_t a[1] = {impl->root_ring_gchandle};
            (void)call_guest_ex(impl, impl->exp.gchandle_free, a, 1u, nullptr, nullptr, 0u,
                                nullptr, nullptr, kShutdownBudget);
        }
    }
    impl->root_ring_obj = 0u;
    impl->root_ring_data = 0u;
    impl->root_ring_gchandle = 0u;
    impl->root_ring_is_fixed = false;
    impl->root_ring_cursor = 0u;
    if (impl->initialized && impl->owns_il2cpp_lifetime && impl->wh && impl->exp.shutdown != 0u) {
        (void)call_guest_ex(impl, impl->exp.shutdown, nullptr, 0u, nullptr, nullptr, 0u, nullptr,
                            nullptr, kShutdownBudget);
        impl->owns_il2cpp_lifetime = false;
    }
    if (impl->wh && impl->wire.free_mem) {
        for (uint64_t a : impl->scratch_pool_64) (void)impl->wire.free_mem(impl->wh, a);
        for (uint64_t a : impl->scratch_pool_256) (void)impl->wire.free_mem(impl->wh, a);
        if (impl->invoke_frame_base != 0u) {
            (void)impl->wire.free_mem(impl->wh, impl->invoke_frame_base);
            impl->invoke_frame_base = 0u;
        }
    }
    impl->invoke_frame_depth = 0u;
    impl->strong_gchandle_targets.clear();
    impl->strong_gchandle_cache_enabled = false;
    impl->cached_ptr_offset_by_class.clear();
    impl->m_string_get_chars = 0u;
    impl->m_string_get_length = 0u;
    impl->scratch_pool_64.clear();
    impl->scratch_pool_256.clear();
    if (impl->wh && impl->wire.unregister_callback) {
        for (const auto& t : impl->trampolines) {
            if (t && t->guest_stub_addr != 0u) {
                (void)impl->wire.unregister_callback(impl->wh, t->guest_stub_addr);
            }
            if (t && t->guest_name_addr != 0u && impl->wire.free_mem) {
                (void)impl->wire.free_mem(impl->wh, t->guest_name_addr);
            }
        }
        if (impl->log_cb_guest_addr != 0u) {
            (void)impl->wire.unregister_callback(impl->wh, impl->log_cb_guest_addr);
            impl->log_cb_guest_addr = 0u;
        }
        if (impl->plugin_cb_guest_addr != 0u) {
            (void)impl->wire.unregister_callback(impl->wh, impl->plugin_cb_guest_addr);
            impl->plugin_cb_guest_addr = 0u;
        }
    }
    if (impl->wh && impl->wire.free_mem) {
        for (uint64_t slab : impl->proxy_slabs) (void)impl->wire.free_mem(impl->wh, slab);
        for (uint64_t a : impl->unsafe_guest_allocs) (void)impl->wire.free_mem(impl->wh, a);
        for (const auto& [a, sz] : impl->span_guest_allocs) {
            (void)sz;
            (void)impl->wire.free_mem(impl->wh, a);
        }
        for (const auto& [a, sz] : impl->unowned_span_allocs) {
            (void)sz;
            (void)impl->wire.free_mem(impl->wh, a);
        }
        for (const auto& [k, a] : impl->burst_shared_mem) {
            (void)k;
            (void)impl->wire.free_mem(impl->wh, a);
        }
        for (const auto& [k, a] : impl->plugin_guest_wstr_cache) {
            (void)k;
            (void)impl->wire.free_mem(impl->wh, a);
        }
    }
    impl->trampolines.clear();
    impl->proxy_slabs.clear();
    impl->proxy_slab_table.clear();
    impl->proxy_free_slots.clear();
    impl->host_to_guest_ptr.clear();
    impl->guest_to_host_ptr.clear();
    impl->unsafe_guest_allocs.clear();
    impl->span_guest_allocs.clear();
    impl->unowned_span_allocs.clear();
    impl->unowned_span_fifo.clear();
    impl->unowned_span_bytes = 0u;
    impl->burst_shared_mem.clear();
    impl->plugin_guest_wstr_cache.clear();
    impl->images_by_name.clear();
    impl->all_images.clear();
    impl->class_name_cache.clear();
    impl->class_ns_cache.clear();
    impl->class_parent_cache.clear();
    impl->class_lookup_cache.clear();
    impl->image_class_cache.clear();
    impl->class_is_valuetype_cache.clear();
    impl->class_is_enum_cache.clear();
    impl->class_is_interface_cache.clear();
    impl->class_value_size_cache.clear();
    impl->array_elem_size_cache.clear();
    impl->system_type_class_cache.clear();
    impl->class_assignable_cache.clear();
    impl->field_lookup_cache.clear();
    impl->field_offset_cache.clear();
    impl->field_info_cache.clear();
    impl->serializable_fields_cache.clear();
    impl->method_invoke_meta_cache.clear();
    impl->method_cache.clear();
    impl->class_methods_cache.clear();
    impl->fast_obj_klass_verified = false;
    impl->fast_str_verified = false;
    impl->fast_arr_len_verified = false;
    impl->fast_direct_ref_write_verified = false;
    impl->unity_images.clear();
    impl->corlib_image = 0u;
    impl->field_defs.clear();
    impl->field_names.clear();
    impl->field_id_by_addr.clear();
    impl->array_read_cache.clear();
    impl->array_read_orig.clear();
    impl->array_read_guest_data_addr = 0u;

    if (impl->wh && impl->wire.destroy) {
        impl->wire.destroy(impl->wh);
        impl->wh = nullptr;
    }
#if !defined(_WIN32)
    if (impl->wire_dl) {
        ::dlclose(impl->wire_dl);
        impl->wire_dl = nullptr;
    }
#endif
    std::memset(&impl->wire, 0, sizeof(impl->wire));
    impl->exp = Il2CppGuestExports{};
    impl->domain_addr = 0u;
    impl->initialized = false;
}

// ---------------------------------------------------------------------------
// proscenia_script_host_vtable_t implementation
// ---------------------------------------------------------------------------

void il2w_destroy(proscenia_script_host_t* host) {
    if (!host) return;
    auto* impl = get_impl(host);
    if (impl) {
        cleanup_wire_host(impl);
        delete impl;
    }
    delete host;
}

proscenia_script_status_t il2w_init(proscenia_script_host_t* host,
                                    const proscenia_script_host_config_t* config,
                                    proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !config) {
        set_err(out_err, "invalid arguments to il2cpp-wire init");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (config->abi_version != PROSCENIA_SCRIPT_ABI_VERSION) {
        set_err(out_err, "ABI version mismatch in il2cpp-wire init");
        return PROSCENIA_SCRIPT_ERR_ABI_MISMATCH;
    }
    if (impl->initialized) return PROSCENIA_SCRIPT_OK;

    impl->log_fn = config->log_fn;
    impl->log_user_data = config->log_user_data;
    if (const char* pe = std::getenv("PROSCENIA_WIRE_PROFILE"); pe && pe[0] == '1') {
        impl->prof_enabled = true;
    }
    impl->init_budget = read_budget_env("PROSCENIA_WIRE_INIT_BUDGET", kDefaultInitBudget);
    impl->call_budget = read_budget_env("PROSCENIA_WIRE_CALL_BUDGET", kDefaultCallBudget);

    const std::string ga_path = resolve_win64_game_assembly_path(config);
    if (ga_path.empty()) {
        set_err(out_err, "could not locate Windows GameAssembly.dll for il2cpp-wire backend");
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    impl->game_root_dir = fs::path(ga_path).parent_path();

    if (config->game_data_utf8) {
        impl->game_data_dir = config->game_data_utf8;
        const fs::path dd(impl->game_data_dir);
        std::error_code ec;
        if (fs::is_directory(dd / "Plugins", ec)) {
            impl->plugins_dir = (dd / "Plugins").string();
        }
    }

    if (!load_wire_dllhost_library(impl, out_err)) {
        return PROSCENIA_SCRIPT_ERR_IO;
    }

    char load_err[512] = {};
    impl->wh = impl->wire.load(ga_path.c_str(), impl->init_budget, load_err, sizeof(load_err));
    if (!impl->wh) {
        set_err(out_err, std::string("wire_dllhost_load failed for ") + ga_path + ": " +
                             (load_err[0] ? load_err : "unknown error"));
        cleanup_wire_host(impl);
        return PROSCENIA_SCRIPT_ERR_IO;
    }
    if (impl->wire.set_jit_enabled) {
        const int32_t want_jit = (config->forbid_jit == 0u) ? 1 : 0;
        const int32_t active = impl->wire.set_jit_enabled(impl->wh, want_jit);
        std::fprintf(stderr, "[il2cpp-wire] JIT requested=%d active=%d\n", want_jit, active);
    }

    if (!resolve_il2cpp_exports(impl, out_err)) {
        cleanup_wire_host(impl);
        return PROSCENIA_SCRIPT_ERR_IO;
    }

    // Configure IL2CPP data/config directories using Windows C:\ paths inside wire's GuestFs.
    std::error_code ec;
    if (!impl->game_data_dir.empty()) {
        const fs::path il2_data = fs::path(impl->game_data_dir) / "il2cpp_data";
        const fs::path chosen_data =
            fs::is_directory(il2_data, ec) ? il2_data : fs::path(impl->game_data_dir);
        std::string guest_data_path =
            to_wire_guest_windows_path(impl->game_root_dir, chosen_data);
        if (guest_data_path.empty()) guest_data_path = chosen_data.string();
        GuestAlloc g_data = guest_alloc_cstr(impl, guest_data_path);
        if (g_data) {
            (void)gcall1(impl, impl->exp.set_data_dir, g_data.addr);
        }

        const fs::path etc_dir = il2_data / "etc";
        if (impl->exp.set_config_dir != 0u && fs::is_directory(etc_dir, ec)) {
            std::string guest_etc = to_wire_guest_windows_path(impl->game_root_dir, etc_dir);
            if (!guest_etc.empty()) {
                GuestAlloc g_etc = guest_alloc_cstr(impl, guest_etc);
                if (g_etc) (void)gcall1(impl, impl->exp.set_config_dir, g_etc.addr);
            }
        }
    }

    // Register optional guest-to-host log & plugin callbacks when wire_dllhost supports them.
    if (impl->wire.register_callback) {
        if (impl->exp.register_log_callback != 0u) {
            impl->log_cb_guest_addr =
                impl->wire.register_callback(impl->wh, &il2cpp_log_trampoline_cb, impl);
            if (impl->log_cb_guest_addr != 0u) {
                (void)gcall1(impl, impl->exp.register_log_callback, impl->log_cb_guest_addr);
            }
        }
        if (impl->exp.set_find_plugin_callback != 0u) {
            impl->plugin_cb_guest_addr =
                impl->wire.register_callback(impl->wh, &il2cpp_find_plugin_trampoline_cb, impl);
            if (impl->plugin_cb_guest_addr != 0u) {
                (void)gcall1(impl, impl->exp.set_find_plugin_callback, impl->plugin_cb_guest_addr);
            }
        }
    }

    // Call il2cpp_init("proscenia").
    GuestAlloc g_dom_name = guest_alloc_cstr(impl, "proscenia");
    if (!g_dom_name) {
        set_err(out_err, "failed to allocate guest string for il2cpp_init");
        cleanup_wire_host(impl);
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    uint64_t init_ret = 0u;
    std::string call_err;
    const uint64_t init_args[1] = {g_dom_name.addr};
    if (!call_guest_ex(impl, impl->exp.init, init_args, 1u, &init_ret, nullptr, 0u, nullptr,
                       &call_err)) {
        set_err(out_err, std::string("il2cpp_init failed in wire interpreter: ") + call_err);
        cleanup_wire_host(impl);
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    if (static_cast<int32_t>(static_cast<uint32_t>(init_ret)) == 0) {
        set_err(out_err, "il2cpp_init(\"proscenia\") returned 0");
        cleanup_wire_host(impl);
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    impl->owns_il2cpp_lifetime = true;

    impl->domain_addr = gcall0(impl, impl->exp.domain_get);
    if (impl->domain_addr == 0u) {
        set_err(out_err, "il2cpp_domain_get() returned null after init");
        cleanup_wire_host(impl);
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }

    impl->cached_obj_hdr_size =
        static_cast<uint32_t>(gcall0(impl, impl->exp.object_header_size));
    impl->cached_arr_hdr_size =
        static_cast<uint32_t>(gcall0(impl, impl->exp.array_object_header_size));

    // Enumerate loaded assemblies and index their Il2CppImage* guest addresses by name.
    GuestAlloc g_count(impl, 8u);
    if (g_count) {
        const uint64_t zero = 0u;
        (void)guest_write_pod(impl, g_count.addr, zero);
        const uint64_t asms_ptr =
            gcall2(impl, impl->exp.domain_get_assemblies, impl->domain_addr, g_count.addr);
        uint64_t asm_count = 0u;
        (void)guest_read_pod(impl, g_count.addr, asm_count);
        impl->stats.loaded_assemblies = asm_count;
        if (asms_ptr != 0u && asm_count > 0u && asm_count < 65536u) {
            std::vector<uint64_t> asm_addrs(static_cast<size_t>(asm_count), 0u);
            if (guest_read(impl, asms_ptr, asm_addrs.data(),
                           asm_addrs.size() * sizeof(uint64_t))) {
                for (uint64_t asm_addr : asm_addrs) {
                    if (asm_addr == 0u) continue;
                    const uint64_t img = gcall1(impl, impl->exp.assembly_get_image, asm_addr);
                    if (img == 0u) continue;
                    impl->all_images.push_back(img);
                    const uint64_t nm_ptr = gcall1(impl, impl->exp.image_get_name, img);
                    const std::string s = guest_read_cstr(impl, nm_ptr);
                    if (s.empty()) continue;
                    impl->images_by_name.emplace(s, img);
                    if (s.size() > 4u && s.ends_with(".dll")) {
                        impl->images_by_name.emplace(s.substr(0u, s.size() - 4u), img);
                    }
                    if (s == "UnityEngine.CoreModule.dll" || s == "UnityEngine.CoreModule") {
                        impl->unity_images.insert(impl->unity_images.begin(), img);
                    } else if (s.starts_with("UnityEngine")) {
                        impl->unity_images.push_back(img);
                    }
                }
            }
        }
    }

    // Cache well-known corlib and UnityEngine classes.
    const uint64_t corlib = gcall0(impl, impl->exp.get_corlib);
    impl->corlib_image = corlib;
    if (corlib != 0u) {
        impl->images_by_name.emplace("mscorlib", corlib);
        impl->images_by_name.emplace("mscorlib.dll", corlib);
        impl->images_by_name.emplace("System.Private.CoreLib", corlib);
        impl->cls_object = guest_class_from_name(impl, corlib, "System", "Object");
        impl->cls_string = guest_class_from_name(impl, corlib, "System", "String");
        impl->cls_byte = guest_class_from_name(impl, corlib, "System", "Byte");
        impl->cls_sbyte = guest_class_from_name(impl, corlib, "System", "SByte");
        impl->cls_int16 = guest_class_from_name(impl, corlib, "System", "Int16");
        impl->cls_uint16 = guest_class_from_name(impl, corlib, "System", "UInt16");
        impl->cls_char = guest_class_from_name(impl, corlib, "System", "Char");
        impl->cls_int32 = guest_class_from_name(impl, corlib, "System", "Int32");
        impl->cls_uint32 = guest_class_from_name(impl, corlib, "System", "UInt32");
        impl->cls_int64 = guest_class_from_name(impl, corlib, "System", "Int64");
        impl->cls_uint64 = guest_class_from_name(impl, corlib, "System", "UInt64");
        impl->cls_single = guest_class_from_name(impl, corlib, "System", "Single");
        impl->cls_double = guest_class_from_name(impl, corlib, "System", "Double");
        impl->cls_boolean = guest_class_from_name(impl, corlib, "System", "Boolean");
    }

    if (auto it = impl->images_by_name.find("UnityEngine.CoreModule");
        it != impl->images_by_name.end()) {
        impl->cls_unity_object = guest_class_from_name(impl, it->second, "UnityEngine", "Object");
        impl->cls_serialize_field =
            guest_class_from_name(impl, it->second, "UnityEngine", "SerializeField");
        impl->cls_serialize_ref =
            guest_class_from_name(impl, it->second, "UnityEngine", "SerializeReference");
    }

    // Allocate guest-side GC root ring + pinned object[] pin stack + strong GCHandle slab pool
    // so objects held on the host C++ stack across subsequent guest allocations remain visible
    // to guest Boehm GC (including incremental write-barrier builds) with minimal round-trips.
    if (impl->exp.gc_alloc_fixed != 0u) {
        const uint64_t ring_bytes =
            static_cast<uint64_t>(Il2CppWireImpl::kRootRingSize) * sizeof(uint64_t);
        const uint64_t blk = gcall1(impl, impl->exp.gc_alloc_fixed, ring_bytes);
        if (blk != 0u) {
            std::vector<uint8_t> zeros(4096u, 0u);
            for (uint64_t off = 0u; off < ring_bytes; off += zeros.size()) {
                const size_t n =
                    static_cast<size_t>(std::min<uint64_t>(zeros.size(), ring_bytes - off));
                (void)guest_write(impl, blk + off, zeros.data(), n);
            }
            impl->root_ring_data = blk;
            impl->root_ring_is_fixed = true;
        }
    }
    if (impl->cls_object != 0u && impl->exp.array_new != 0u && impl->exp.gchandle_new != 0u) {
        const uint64_t parr = gcall2(impl, impl->exp.array_new, impl->cls_object,
                                     Il2CppWireImpl::kPinStackCap);
        if (parr != 0u) {
            const uint64_t pgh = gcall2(impl, impl->exp.gchandle_new, parr, 1u);
            if (pgh != 0u) {
                impl->pin_stack_obj = parr;
                impl->pin_stack_gchandle = pgh;
                impl->pin_stack_data = parr + impl->cached_arr_hdr_size;
            }
        }
        if (impl->exp.gchandle_free != 0u) {
            impl->host_strong_pool_enabled = true;
        }
    }
    // Verify at runtime whether il2cpp_gc_wbarrier_set_field is a plain Win64 store
    // (`mov [rdx], r8; ret` == 4c 89 02 c3, optionally behind one jmp rel32 thunk).
    if (impl->exp.gc_wbarrier_set_field != 0u) {
        uint64_t code_addr = impl->exp.gc_wbarrier_set_field;
        uint8_t insns[8] = {};
        if (guest_read(impl, code_addr, insns, sizeof(insns))) {
            if (insns[0] == 0xE9u) {
                int32_t disp = 0;
                std::memcpy(&disp, insns + 1, sizeof(disp));
                code_addr = static_cast<uint64_t>(static_cast<int64_t>(code_addr + 5u) + disp);
                (void)guest_read(impl, code_addr, insns, sizeof(insns));
            }
            if (insns[0] == 0x4Cu && insns[1] == 0x89u && insns[2] == 0x02u &&
                insns[3] == 0xC3u) {
                impl->fast_direct_ref_write_verified = true;
            }
        }
    }
    // Pin a single immutable empty Il2CppString* ("") for zero-call empty string creation.
    if (impl->exp.string_new_len != 0u && impl->pin_stack_data != 0u) {
        const uint64_t es = guest_string_new(impl, "");
        if (es != 0u) {
            // Reserve slot 0 of the pin stack permanently for empty_guest_string.
            impl->empty_guest_string = es;
            guest_write_ref_slot(impl, impl->pin_stack_obj, impl->pin_stack_data, es);
            impl->pin_stack_depth = 1u;
        }
    }
    if (impl->root_ring_data == 0u && impl->cls_object != 0u && impl->exp.array_new != 0u &&
        impl->exp.gchandle_new != 0u) {
        const uint64_t arr =
            gcall2(impl, impl->exp.array_new, impl->cls_object, Il2CppWireImpl::kRootRingSize);
        if (arr != 0u) {
            const uint64_t gh = gcall2(impl, impl->exp.gchandle_new, arr, 1u);
            if (gh != 0u) {
                impl->root_ring_obj = arr;
                impl->root_ring_gchandle = gh;
                impl->root_ring_data = arr + impl->cached_arr_hdr_size;
            }
        }
    }

    // Probe & dynamically verify immutable IL2CPP object/string/array header layouts so hot-path
    // reads avoid guest interpreter round-trips while staying 100% version-agnostic.
    if (impl->cls_object != 0u && impl->exp.object_new != 0u) {
        const uint64_t probe_obj = gcall1(impl, impl->exp.object_new, impl->cls_object);
        if (probe_obj != 0u) {
            uint64_t word0 = 0u;
            if (guest_read_pod(impl, probe_obj, word0) && word0 == impl->cls_object &&
                gcall1(impl, impl->exp.object_get_class, probe_obj) == impl->cls_object) {
                impl->fast_obj_klass_verified = true;
            }
            // Verify strong GCHandle target stability (IL2CPP uses non-moving Boehm GC).
            if (impl->exp.gchandle_new != 0u && impl->exp.gchandle_get_target != 0u &&
                impl->exp.gchandle_free != 0u) {
                const uint64_t pgh = gcall2(impl, impl->exp.gchandle_new, probe_obj, 0u);
                if (pgh != 0u) {
                    const uint64_t resolved = gcall1(impl, impl->exp.gchandle_get_target, pgh);
                    (void)gcall1(impl, impl->exp.gchandle_free, pgh);
                    if (resolved == probe_obj) {
                        impl->strong_gchandle_cache_enabled = true;
                    }
                }
            }
        }
    }
    if (impl->wire.alloc) {
        impl->invoke_frame_base =
            impl->wire.alloc(impl->wh, static_cast<uint64_t>(Il2CppWireImpl::kInvokeFrameSlots) *
                                           Il2CppWireImpl::kInvokeFrameStride);
    }
    if (impl->cls_string != 0u && impl->exp.class_get_method_from_name != 0u) {
        GuestAlloc g_gc = guest_alloc_cstr(impl, "get_Chars");
        if (g_gc) {
            impl->m_string_get_chars =
                gcall3(impl, impl->exp.class_get_method_from_name, impl->cls_string, g_gc.addr, 1u);
        }
        GuestAlloc g_gl = guest_alloc_cstr(impl, "get_Length");
        if (g_gl) {
            impl->m_string_get_length =
                gcall3(impl, impl->exp.class_get_method_from_name, impl->cls_string, g_gl.addr, 0u);
        }
    }
    if (impl->exp.string_new_len != 0u && impl->exp.string_length != 0u &&
        impl->exp.string_chars != 0u) {
        const uint64_t probe_s = guest_string_new(impl, "ab");
        if (probe_s != 0u) {
            const int32_t slen = static_cast<int32_t>(
                static_cast<uint32_t>(gcall1(impl, impl->exp.string_length, probe_s)));
            const uint64_t schars = gcall1(impl, impl->exp.string_chars, probe_s);
            int32_t raw_len = 0;
            uint16_t raw_ch[2] = {};
            if (slen == 2 && schars > probe_s && (schars - probe_s) < 64u &&
                guest_read_pod(impl, probe_s + impl->cached_obj_hdr_size, raw_len) &&
                raw_len == 2 && guest_read(impl, schars, raw_ch, sizeof(raw_ch)) &&
                raw_ch[0] == 'a' && raw_ch[1] == 'b') {
                impl->fast_str_len_off = impl->cached_obj_hdr_size;
                impl->fast_str_chars_off = static_cast<uint32_t>(schars - probe_s);
                impl->fast_str_verified = true;
            }
        }
    }
    if (impl->cls_byte != 0u && impl->exp.array_new != 0u && impl->exp.array_length != 0u &&
        impl->cached_arr_hdr_size >= impl->cached_obj_hdr_size + 8u) {
        const uint64_t a1 = gcall2(impl, impl->exp.array_new, impl->cls_byte, 7u);
        const uint64_t a2 = gcall2(impl, impl->exp.array_new, impl->cls_byte, 13u);
        if (a1 != 0u && a2 != 0u) {
            for (uint32_t off = impl->cached_obj_hdr_size; off + 8u <= impl->cached_arr_hdr_size;
                 off += 8u) {
                uint64_t v1 = 0u, v2 = 0u;
                if (guest_read_pod(impl, a1 + off, v1) && guest_read_pod(impl, a2 + off, v2) &&
                    v1 == 7u && v2 == 13u) {
                    impl->fast_arr_len_off = off;
                    impl->fast_arr_len_verified = true;
                    break;
                }
            }
        }
    }

    if (impl->host_strong_pool_enabled) {
        const uint64_t arr =
            gcall2(impl, impl->exp.array_new, impl->cls_object,
                   Il2CppWireImpl::kHostStrongSlabSlots);
        if (arr != 0u) {
            const uint64_t pin = gcall2(impl, impl->exp.gchandle_new, arr, 1u);
            if (pin != 0u) {
                const uint64_t slab = arr + impl->cached_arr_hdr_size;
                impl->host_strong_slab_objs.push_back(arr);
                impl->host_strong_slabs.push_back(slab);
                impl->host_strong_slab_pins.push_back(pin);
                impl->host_strong_slots.resize(Il2CppWireImpl::kHostStrongSlabSlots);
                impl->host_strong_free.reserve(Il2CppWireImpl::kHostStrongSlabSlots);
                for (uint32_t i = Il2CppWireImpl::kHostStrongSlabSlots; i > 0u; --i) {
                    impl->host_strong_free.push_back(i - 1u);
                }
            }
        }
    }

    impl->initialized = true;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_shutdown(proscenia_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_OK;
    if (impl->prof_enabled) {
        const uint64_t total_ret =
            (impl->wh && impl->wire.retired_instructions) ? impl->wire.retired_instructions(impl->wh) : 0u;
        const uint64_t steady_ret =
            (total_ret >= impl->prof_steady_start_retired && impl->prof_steady_start_retired > 0u)
                ? (total_ret - impl->prof_steady_start_retired)
                : 0u;
        auto ns_ms = [](uint64_t ns) -> double { return static_cast<double>(ns) / 1e6; };
        auto bytes_mb = [](uint64_t b) -> double {
            return static_cast<double>(b) / (1024.0 * 1024.0);
        };
        const uint64_t wire_only_ns =
            (impl->prof_steady_call_ex_ns > impl->prof_steady_icall_total_ns)
                ? (impl->prof_steady_call_ex_ns - impl->prof_steady_icall_total_ns)
                : 0u;
        std::fprintf(stderr,
                     "\n=== PROSCENIA_WIRE_PROFILE ===\n"
                     "TOTAL: call_ex=%llu (%.1fms) icalls=%llu (tot=%.1fms host=%.1fms marshal=%.1fms) "
                     "reads=%llu (%.1fms, %.1fMB) writes=%llu (%.1fms, %.1fMB) retired=%llu\n"
                     "STEADY(invoke>=300k): call_ex=%llu (%.1fms) icalls=%llu (tot=%.1fms host=%.1fms marshal=%.1fms) "
                     "reads=%llu writes=%llu allocs=%llu retired=%llu (wire_only=%.1fms, MIPS=%.2f)\n",
                     static_cast<unsigned long long>(impl->prof_call_ex_calls),
                     ns_ms(impl->prof_call_ex_ns),
                     static_cast<unsigned long long>(impl->prof_icall_calls),
                     ns_ms(impl->prof_icall_total_ns), ns_ms(impl->prof_icall_host_ns),
                     ns_ms(impl->prof_icall_total_ns - impl->prof_icall_host_ns),
                     static_cast<unsigned long long>(impl->prof_read_calls),
                     ns_ms(impl->prof_read_ns), bytes_mb(impl->prof_read_bytes),
                     static_cast<unsigned long long>(impl->prof_write_calls),
                     ns_ms(impl->prof_write_ns), bytes_mb(impl->prof_write_bytes),
                     static_cast<unsigned long long>(total_ret),
                     static_cast<unsigned long long>(impl->prof_steady_call_ex),
                     ns_ms(impl->prof_steady_call_ex_ns),
                     static_cast<unsigned long long>(impl->prof_steady_icall_calls),
                     ns_ms(impl->prof_steady_icall_total_ns),
                     ns_ms(impl->prof_steady_icall_host_ns),
                     ns_ms(impl->prof_steady_icall_total_ns - impl->prof_steady_icall_host_ns),
                     static_cast<unsigned long long>(impl->prof_steady_read_calls),
                     static_cast<unsigned long long>(impl->prof_steady_write_calls),
                     static_cast<unsigned long long>(impl->prof_steady_alloc_calls),
                     static_cast<unsigned long long>(steady_ret), ns_ms(wire_only_ns),
                     (wire_only_ns > 0u)
                         ? (static_cast<double>(steady_ret) / static_cast<double>(wire_only_ns) *
                            1000.0)
                         : 0.0);
        // Top 15 steady-state methods
        std::vector<std::pair<uint64_t, Il2CppWireImpl::ProfEntry>> ms(
            impl->prof_steady_methods.begin(), impl->prof_steady_methods.end());
        std::sort(ms.begin(), ms.end(),
                  [](const auto& a, const auto& b) { return a.second.total_ns > b.second.total_ns; });
        std::fprintf(stderr, "-- Top 15 steady il2w_invoke_method:\n");
        for (size_t i = 0; i < std::min<size_t>(15u, ms.size()); ++i) {
            const uint64_t mh = ms[i].first;
            const uint64_t cls = gcall1(impl, impl->exp.method_get_class, mh);
            const std::string mnm = guest_read_cstr(impl, gcall1(impl, impl->exp.method_get_name, mh));
            std::fprintf(stderr, "  %2zu. %s.%s::%s  cnt=%llu  tot=%.2fms  ret=%llu\n", i + 1u,
                         cached_class_ns(impl, cls).c_str(), cached_class_name(impl, cls).c_str(),
                         mnm.c_str(), static_cast<unsigned long long>(ms[i].second.count),
                         ns_ms(ms[i].second.total_ns),
                         static_cast<unsigned long long>(ms[i].second.retired));
        }
        // Top 15 steady-state icalls
        std::vector<std::pair<const char*, Il2CppWireImpl::ProfEntry>> ics(
            impl->prof_steady_icalls.begin(), impl->prof_steady_icalls.end());
        std::sort(ics.begin(), ics.end(),
                  [](const auto& a, const auto& b) { return a.second.total_ns > b.second.total_ns; });
        std::fprintf(stderr, "-- Top 15 steady icalls:\n");
        for (size_t i = 0; i < std::min<size_t>(15u, ics.size()); ++i) {
            std::fprintf(stderr, "  %2zu. %s  cnt=%llu  tot=%.2fms  host=%.2fms  marshal=%.2fms\n",
                         i + 1u, ics[i].first, static_cast<unsigned long long>(ics[i].second.count),
                         ns_ms(ics[i].second.total_ns), ns_ms(ics[i].second.host_ns),
                         ns_ms(ics[i].second.total_ns - ics[i].second.host_ns));
        }
        // Top 10 steady-state call_ex targets (identifies hot gcall* C-API exports!)
        std::vector<std::pair<uint64_t, Il2CppWireImpl::ProfEntry>> tgts(
            impl->prof_steady_targets.begin(), impl->prof_steady_targets.end());
        std::sort(tgts.begin(), tgts.end(),
                  [](const auto& a, const auto& b) { return a.second.total_ns > b.second.total_ns; });
        std::fprintf(stderr, "-- Top 10 steady call_ex targets:\n");
        for (size_t i = 0; i < std::min<size_t>(10u, tgts.size()); ++i) {
            const uint64_t addr = tgts[i].first;
            const char* label = (addr == impl->exp.runtime_invoke) ? "il2cpp_runtime_invoke"
                                : (addr == impl->exp.gchandle_get_target) ? "il2cpp_gchandle_get_target"
                                : (addr == impl->exp.string_new_len) ? "il2cpp_string_new_len"
                                : (addr == impl->exp.object_new) ? "il2cpp_object_new"
                                : (addr == impl->exp.object_unbox) ? "il2cpp_object_unbox"
                                : (addr == impl->exp.field_set_value_object) ? "il2cpp_field_set_value_object"
                                : (addr == impl->exp.gc_wbarrier_set_field) ? "il2cpp_gc_wbarrier_set_field"
                                : (addr == impl->exp.array_new) ? "il2cpp_array_new"
                                : (addr == impl->exp.gchandle_new) ? "il2cpp_gchandle_new"
                                : (addr == impl->exp.gchandle_free) ? "il2cpp_gchandle_free"
                                : "other";
            std::fprintf(stderr, "  %2zu. 0x%llx (%s)  cnt=%llu  tot=%.2fms  ret=%llu\n", i + 1u,
                         static_cast<unsigned long long>(addr), label,
                         static_cast<unsigned long long>(tgts[i].second.count),
                         ns_ms(tgts[i].second.total_ns),
                         static_cast<unsigned long long>(tgts[i].second.retired));
        }
        std::fflush(stderr);
    }
    cleanup_wire_host(impl);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_register_icall(proscenia_script_host_t* host,
                                              const char* signature_utf8, proscenia_icall_fn fn,
                                              void* user_data) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !signature_utf8 || !fn) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const std::string sig(signature_utf8);
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        impl->icalls[sig] = RegisteredIcallEntry{fn, user_data};
    }

    if (!impl->wire.register_callback || impl->exp.add_internal_call == 0u) {
        return PROSCENIA_SCRIPT_OK;
    }

    // Parse "Namespace.Class::Method" (optional "(Params...)").
    const size_t sep = sig.find("::");
    if (sep == std::string::npos || sep == 0u || sep + 2u >= sig.size()) {
        return PROSCENIA_SCRIPT_OK;
    }
    const std::string full_cls = sig.substr(0u, sep);
    const std::string method_part = sig.substr(sep + 2u);
    const size_t lparen = method_part.find('(');
    const bool has_explicit_params = (lparen != std::string::npos);
    const std::string method_name =
        has_explicit_params ? method_part.substr(0u, lparen) : method_part;

    const size_t nest = full_cls.find_first_of("+/");
    const size_t dot = full_cls.rfind('.', nest == std::string::npos ? std::string::npos : nest);
    const std::string ns = (dot == std::string::npos) ? std::string{} : full_cls.substr(0u, dot);
    const std::string cls_name =
        (dot == std::string::npos) ? full_cls : full_cls.substr(dot + 1u);

    const uint64_t klass = find_class_any_image(impl, ns.c_str(), cls_name.c_str());
    if (klass == 0u) return PROSCENIA_SCRIPT_OK;

    // Scan and cache all methods of `klass` once to avoid repeated interpreter walks.
    const std::vector<Il2CppWireImpl::CachedMethodEntry>* entries = nullptr;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        auto cit = impl->class_methods_cache.find(klass);
        if (cit == impl->class_methods_cache.end()) {
            std::unordered_map<std::string, std::vector<Il2CppWireImpl::CachedMethodEntry>> by_name;
            GuestAlloc g_iter(impl, 8u);
            GuestAlloc g_iflags(impl, 4u);
            if (g_iter) {
                const uint64_t zero = 0u;
                (void)guest_write_pod(impl, g_iter.addr, zero);
                while (uint64_t m = gcall2(impl, impl->exp.class_get_methods, klass, g_iter.addr)) {
                    const uint64_t mn_ptr = gcall1(impl, impl->exp.method_get_name, m);
                    std::string mn = guest_read_cstr(impl, mn_ptr);
                    if (mn.empty()) continue;
                    uint32_t iflags = 0u;
                    if (g_iflags) {
                        (void)guest_write_pod(impl, g_iflags.addr, iflags);
                        (void)gcall2(impl, impl->exp.method_get_flags, m, g_iflags.addr);
                        (void)guest_read_pod(impl, g_iflags.addr, iflags);
                    }
                    by_name[std::move(mn)].push_back(
                        Il2CppWireImpl::CachedMethodEntry{m, (iflags & 0x1000u) != 0u});
                }
            }
            cit = impl->class_methods_cache.emplace(klass, std::move(by_name)).first;
        }
        if (auto mit = cit->second.find(method_name); mit != cit->second.end()) {
            entries = &mit->second;
        }
    }
    if (!entries || entries->empty()) return PROSCENIA_SCRIPT_OK;

    std::vector<uint64_t> matching;
    for (const auto& e : *entries) {
        if (e.is_icall) matching.push_back(e.addr);
    }
    if (matching.empty()) {
        for (const auto& e : *entries) matching.push_back(e.addr);
    }
    if (matching.empty()) return PROSCENIA_SCRIPT_OK;

    auto bind_method = [&](uint64_t m, const std::string& reg_name) {
        auto slot = std::make_unique<IcallTrampolineSlot>();
        slot->host = host;
        slot->impl = impl;
        slot->fn = fn;
        slot->user_data = user_data;
        slot->signature = reg_name;
        slot->special = classify_icall_special(reg_name);

        const bool is_inst = ((gcall1(impl, impl->exp.method_is_instance, m) & 0xFFu) != 0u);
        if (is_inst) {
            slot->params.push_back(Win64ParamPlan{Win64ParamKind::Object, 8u});
        }
        const uint32_t pcnt =
            static_cast<uint32_t>(gcall1(impl, impl->exp.method_get_param_count, m));
        for (uint32_t i = 0; i < pcnt; ++i) {
            const uint64_t pt = gcall2(impl, impl->exp.method_get_param, m, i);
            slot->params.push_back(classify_win64_param(impl, pt));
        }
        const uint64_t rt = gcall1(impl, impl->exp.method_get_return_type, m);
        slot->ret_kind = classify_win64_return(impl, rt);

        if (slot->special == IcallSpecialKind::None && !win64_ret_uses_sret(slot->ret_kind) &&
            slot->params.size() <= 4u) {
            bool reg_only = true;
            for (const auto& pp : slot->params) {
                switch (pp.kind) {
                    case Win64ParamKind::Object:
                    case Win64ParamKind::Ptr:
                    case Win64ParamKind::Bool:
                    case Win64ParamKind::I32:
                    case Win64ParamKind::U32:
                    case Win64ParamKind::I64:
                    case Win64ParamKind::U64:
                    case Win64ParamKind::F32:
                    case Win64ParamKind::F64:
                    case Win64ParamKind::Vec2:
                        break;
                    default:
                        reg_only = false;
                        break;
                }
                if (!reg_only) break;
            }
            slot->is_fast_reg_only = reg_only;
        }

        const uint64_t stub_addr =
            impl->wire.register_callback(impl->wh, &icall_trampoline_cb, slot.get());
        if (stub_addr == 0u) return;
        slot->guest_stub_addr = stub_addr;

        // Keep guest name string alive for the lifetime of the host in case IL2CPP stores the
        // raw const char* pointer without copying.
        GuestAlloc g_name = guest_alloc_cstr(impl, reg_name);
        if (g_name) {
            slot->guest_name_addr = g_name.release();
            (void)gcall2(impl, impl->exp.add_internal_call, slot->guest_name_addr, stub_addr);
            if (const char* tr = std::getenv("PROSCENIA_TRACE_ICALLS"); tr && tr[0] == '1') {
                const uint64_t resolved = impl->exp.resolve_icall
                                              ? gcall1(impl, impl->exp.resolve_icall,
                                                       slot->guest_name_addr)
                                              : 0u;
                std::fprintf(stderr, "[IL2CPP-WIRE] bound %s -> stub=0x%llx resolved=0x%llx\n",
                             reg_name.c_str(), static_cast<unsigned long long>(stub_addr),
                             static_cast<unsigned long long>(resolved));
            }
        }
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        impl->trampolines.push_back(std::move(slot));
    };

    if (matching.size() == 1u || has_explicit_params) {
        bind_method(matching[0], sig);
        return PROSCENIA_SCRIPT_OK;
    }

    bind_method(matching[0], sig);
    if (impl->exp.type_get_name != 0u) {
        for (uint64_t m : matching) {
            std::string qual = full_cls + "::" + method_name + "(";
            const uint32_t pcnt =
                static_cast<uint32_t>(gcall1(impl, impl->exp.method_get_param_count, m));
            for (uint32_t i = 0; i < pcnt; ++i) {
                if (i > 0u) qual.push_back(',');
                const uint64_t pt = gcall2(impl, impl->exp.method_get_param, m, i);
                const uint64_t tn = gcall1(impl, impl->exp.type_get_name, pt);
                if (tn != 0u) {
                    qual.append(guest_read_cstr(impl, tn));
                    if (impl->exp.free_mem != 0u) (void)gcall1(impl, impl->exp.free_mem, tn);
                }
            }
            qual.push_back(')');
            bind_method(m, qual);
        }
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_invoke_icall(proscenia_script_host_t* host,
                                            const char* signature_utf8, uint32_t argc,
                                            const proscenia_value_t* argv,
                                            proscenia_value_t* out_result,
                                            proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !signature_utf8) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    RegisteredIcallEntry entry{};
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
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

proscenia_script_status_t il2w_load_assembly_bytes(proscenia_script_host_t* host,
                                                   const char* assembly_name_utf8,
                                                   const uint8_t* /*bytes*/, size_t /*size*/,
                                                   proscenia_vm_assembly_t* out_assembly,
                                                   proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !assembly_name_utf8 || !out_assembly) {
        set_err(out_err, "invalid arguments to il2cpp-wire load_assembly_bytes");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const std::string key(assembly_name_utf8);
    if (auto it = impl->images_by_name.find(key); it != impl->images_by_name.end()) {
        *out_assembly = it->second;
        return PROSCENIA_SCRIPT_OK;
    }
    if (key.size() > 4u && key.ends_with(".dll")) {
        if (auto it = impl->images_by_name.find(key.substr(0u, key.size() - 4u));
            it != impl->images_by_name.end()) {
            *out_assembly = it->second;
            return PROSCENIA_SCRIPT_OK;
        }
    }
    set_err(out_err, std::string("IL2CPP assembly not found: ") + key);
    return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
}

proscenia_script_status_t il2w_load_assembly_file(proscenia_script_host_t* host,
                                                  const char* path_utf8,
                                                  proscenia_vm_assembly_t* out_assembly,
                                                  proscenia_error_buf_t* out_err) {
    if (!path_utf8) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    const std::string stem = fs::path(path_utf8).stem().string();
    return il2w_load_assembly_bytes(host, stem.c_str(), nullptr, 0u, out_assembly, out_err);
}

proscenia_script_status_t il2w_find_class(proscenia_script_host_t* host,
                                          proscenia_vm_assembly_t assembly,
                                          const char* namespace_utf8, const char* class_name_utf8,
                                          proscenia_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !class_name_utf8 || !out_class) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t klass = (assembly != PROSCENIA_VM_HANDLE_NULL)
                               ? find_class_in_image(impl, assembly, namespace_utf8,
                                                     class_name_utf8)
                               : find_class_any_image(impl, namespace_utf8, class_name_utf8);
    if (klass == 0u) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_class = klass;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_find_method(proscenia_script_host_t* host,
                                           proscenia_vm_class_t klass_h,
                                           const char* method_name_utf8, uint32_t param_count,
                                           proscenia_vm_method_t* out_method) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || klass_h == PROSCENIA_VM_HANDLE_NULL || !method_name_utf8 ||
        !out_method) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    Il2CppWireImpl::MethodCacheKey key{klass_h, method_name_utf8, param_count};
    if (auto it = impl->method_cache.find(key); it != impl->method_cache.end()) {
        if (it->second == 0u) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        *out_method = it->second;
        return PROSCENIA_SCRIPT_OK;
    }
    GuestAlloc g_name = guest_alloc_cstr(impl, method_name_utf8);
    if (!g_name) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    const uint64_t pcnt =
        (param_count == UINT32_MAX) ? static_cast<uint64_t>(static_cast<int64_t>(-1))
                                    : static_cast<uint64_t>(param_count);
    for (uint64_t c = klass_h; c != 0u; c = cached_class_parent(impl, c)) {
        if (uint64_t m = gcall3(impl, impl->exp.class_get_method_from_name, c, g_name.addr, pcnt)) {
            impl->method_cache.emplace(std::move(key), m);
            *out_method = m;
            return PROSCENIA_SCRIPT_OK;
        }
    }
    impl->method_cache.emplace(std::move(key), 0u);
    return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
}

proscenia_script_status_t il2w_create_object(proscenia_script_host_t* host,
                                             proscenia_vm_class_t klass_h,
                                             proscenia_vm_object_t* out_object,
                                             proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || klass_h == PROSCENIA_VM_HANDLE_NULL || !out_object) {
        set_err(out_err, "invalid arguments to il2cpp-wire create_object");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t obj = gcall1(impl, impl->exp.object_new, klass_h);
    if (obj == 0u) {
        set_err(out_err, "il2cpp_object_new returned null");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    pin_recent_guest_object(impl, obj);
    *out_object = obj;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_retain_handle(proscenia_script_host_t* host,
                                             proscenia_vm_object_t obj, int32_t is_weak,
                                             proscenia_vm_gc_handle_t* out_handle) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !out_handle) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (!is_weak && impl->host_strong_pool_enabled) {
        uint32_t idx = UINT32_MAX;
        uint64_t slab_obj = 0u;
        uint64_t slot_addr = 0u;
        {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            if (impl->host_strong_free.empty()) {
                ScopedWireGcPin obj_pin(impl, obj);
                const uint64_t arr = gcall2(impl, impl->exp.array_new, impl->cls_object,
                                            Il2CppWireImpl::kHostStrongSlabSlots);
                if (arr != 0u) {
                    const uint64_t pin = gcall2(impl, impl->exp.gchandle_new, arr, 1u);
                    if (pin != 0u) {
                        const uint64_t slab = arr + impl->cached_arr_hdr_size;
                        const uint32_t base_idx =
                            static_cast<uint32_t>(impl->host_strong_slots.size());
                        impl->host_strong_slab_objs.push_back(arr);
                        impl->host_strong_slabs.push_back(slab);
                        impl->host_strong_slab_pins.push_back(pin);
                        impl->host_strong_slots.resize(base_idx +
                                                       Il2CppWireImpl::kHostStrongSlabSlots);
                        impl->host_strong_free.reserve(impl->host_strong_free.size() +
                                                       Il2CppWireImpl::kHostStrongSlabSlots);
                        for (uint32_t i = Il2CppWireImpl::kHostStrongSlabSlots; i > 0u; --i) {
                            impl->host_strong_free.push_back(base_idx + (i - 1u));
                        }
                    }
                }
            }
            if (!impl->host_strong_free.empty()) {
                idx = impl->host_strong_free.back();
                impl->host_strong_free.pop_back();
                const uint32_t slab_i = idx / Il2CppWireImpl::kHostStrongSlabSlots;
                const uint32_t off_i = idx % Il2CppWireImpl::kHostStrongSlabSlots;
                slab_obj = impl->host_strong_slab_objs[slab_i];
                slot_addr = impl->host_strong_slabs[slab_i] + static_cast<uint64_t>(off_i) * 8u;
            }
        }
        if (idx != UINT32_MAX) {
            guest_write_ref_slot(impl, slab_obj, slot_addr, obj);
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            auto& s = impl->host_strong_slots[idx];
            s.obj = obj;
            s.real_gchandle = 0u;
            s.alive = true;
            *out_handle = Il2CppWireImpl::kHostStrongHandleTag | static_cast<uint64_t>(idx);
            return PROSCENIA_SCRIPT_OK;
        }
    }
    const uint64_t gh = is_weak ? gcall2(impl, impl->exp.gchandle_new_weakref, obj, 0u)
                                : gcall2(impl, impl->exp.gchandle_new, obj, 0u);
    if (gh == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    if (!is_weak && impl->strong_gchandle_cache_enabled) {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        impl->strong_gchandle_targets[gh] = obj;
    }
    *out_handle = gh;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_release_handle(proscenia_script_host_t* host,
                                              proscenia_vm_gc_handle_t handle) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || handle == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if ((handle & Il2CppWireImpl::kHostStrongHandleTag) != 0u) {
        const uint64_t raw_idx = handle & ~Il2CppWireImpl::kHostStrongHandleTag;
        uint64_t real_gh = 0u;
        {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            if (raw_idx >= impl->host_strong_slots.size()) {
                return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            }
            const uint32_t idx = static_cast<uint32_t>(raw_idx);
            auto& s = impl->host_strong_slots[idx];
            if (!s.alive) return PROSCENIA_SCRIPT_OK;
            const uint32_t slab_i = idx / Il2CppWireImpl::kHostStrongSlabSlots;
            const uint32_t off_i = idx % Il2CppWireImpl::kHostStrongSlabSlots;
            const uint64_t slot_addr =
                impl->host_strong_slabs[slab_i] + static_cast<uint64_t>(off_i) * 8u;
            const uint64_t zero = 0u;
            (void)guest_write_pod(impl, slot_addr, zero);
            real_gh = s.real_gchandle;
            s.obj = 0u;
            s.real_gchandle = 0u;
            s.alive = false;
            impl->host_strong_free.push_back(idx);
        }
        if (real_gh != 0u && impl->exp.gchandle_free != 0u) {
            (void)gcall1(impl, impl->exp.gchandle_free, real_gh);
        }
        return PROSCENIA_SCRIPT_OK;
    }
    if (impl->strong_gchandle_cache_enabled) {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        impl->strong_gchandle_targets.erase(handle);
    }
    (void)gcall1(impl, impl->exp.gchandle_free, handle);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_resolve_handle(proscenia_script_host_t* host,
                                              proscenia_vm_gc_handle_t handle,
                                              proscenia_vm_object_t* out_obj) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_obj) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (handle == PROSCENIA_VM_HANDLE_NULL) {
        *out_obj = PROSCENIA_VM_HANDLE_NULL;
        return PROSCENIA_SCRIPT_OK;
    }
    if ((handle & Il2CppWireImpl::kHostStrongHandleTag) != 0u) {
        const uint64_t raw_idx = handle & ~Il2CppWireImpl::kHostStrongHandleTag;
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (raw_idx < impl->host_strong_slots.size() && impl->host_strong_slots[raw_idx].alive) {
            *out_obj = impl->host_strong_slots[raw_idx].obj;
            return PROSCENIA_SCRIPT_OK;
        }
        *out_obj = PROSCENIA_VM_HANDLE_NULL;
        return PROSCENIA_SCRIPT_OK;
    }
    if (impl->strong_gchandle_cache_enabled) {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto it = impl->strong_gchandle_targets.find(handle);
            it != impl->strong_gchandle_targets.end()) {
            *out_obj = it->second;
            return PROSCENIA_SCRIPT_OK;
        }
    }
    const uint64_t resolved = gcall1(impl, impl->exp.gchandle_get_target, handle);
    if (resolved != 0u) pin_recent_guest_object(impl, resolved);
    *out_obj = resolved;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_invoke_method(proscenia_script_host_t* host,
                                             proscenia_vm_method_t method_h,
                                             proscenia_vm_object_t instance_or_null, uint32_t argc,
                                             const proscenia_value_t* argv,
                                             proscenia_value_t* out_result,
                                             proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || method_h == PROSCENIA_VM_HANDLE_NULL) {
        set_err(out_err, "invalid arguments to il2cpp-wire invoke_method");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }

    // Fast direct memory reads for System.String::get_Length() and get_Chars(int).
    if (impl->fast_str_verified && instance_or_null != 0u) {
        if (method_h == impl->m_string_get_length) {
            int32_t len = 0;
            if (guest_read_pod(impl, instance_or_null + impl->fast_str_len_off, len)) {
                ++impl->stats.method_invokes;
                if (out_result) {
                    out_result->kind = PROSCENIA_VAL_I32;
                    out_result->as.i32 = len;
                }
                return PROSCENIA_SCRIPT_OK;
            }
        } else if (method_h == impl->m_string_get_chars && argc >= 1u && argv &&
                   argv[0].kind == PROSCENIA_VAL_I32) {
            const int32_t idx = argv[0].as.i32;
            int32_t len = 0;
            if (idx >= 0 && guest_read_pod(impl, instance_or_null + impl->fast_str_len_off, len) &&
                idx < len) {
                uint16_t ch = 0u;
                if (guest_read_pod(impl,
                                   instance_or_null + impl->fast_str_chars_off +
                                       static_cast<uint64_t>(idx) * 2u,
                                   ch)) {
                    ++impl->stats.method_invokes;
                    if (out_result) {
                        out_result->kind = PROSCENIA_VAL_I32;
                        out_result->as.i32 = static_cast<int32_t>(ch);
                    }
                    return PROSCENIA_SCRIPT_OK;
                }
            }
        }
    }

    const auto& meta = cached_method_invoke_meta(impl, method_h);
    // Direct guest-memory fast path for System.Collections.Generic.List<RefType>::Add/Clear.
    if (meta.fast_kind == Il2CppWireImpl::FastMethodKind::ListRefAdd &&
        instance_or_null != 0u && argc >= 1u && argv && argv[0].kind == PROSCENIA_VAL_OBJECT) {
        uint64_t items_arr = 0u;
        int32_t sz = 0;
        int32_t ver = 0;
        if (guest_read_pod(impl, instance_or_null + meta.list_items_off, items_arr) &&
            items_arr != 0u &&
            guest_read_pod(impl, instance_or_null + meta.list_size_off, sz) && sz >= 0 &&
            guest_read_pod(impl, instance_or_null + meta.list_version_off, ver)) {
            uint64_t cap = 0u;
            if (guest_read_pod(impl, items_arr + impl->fast_arr_len_off, cap) &&
                static_cast<uint64_t>(sz) < cap && cap <= 256ULL * 1024ULL * 1024ULL) {
                const uint64_t item_obj = argv[0].as.obj;
                bool type_ok = (item_obj == 0u);
                if (!type_ok && meta.list_elem_cls != 0u) {
                    const uint64_t obj_cls = fast_object_get_class(impl, item_obj);
                    type_ok = (obj_cls == meta.list_elem_cls) ||
                              guest_class_is_assignable_from(impl, meta.list_elem_cls, obj_cls);
                }
                if (type_ok) {
                    const uint64_t elem_addr = items_arr + impl->cached_arr_hdr_size +
                                               static_cast<uint64_t>(sz) * 8u;
                    const int32_t new_sz = sz + 1;
                    const int32_t new_ver = ver + 1;
                    if (guest_write_pod(impl, elem_addr, item_obj) &&
                        guest_write_pod(impl, instance_or_null + meta.list_size_off, new_sz) &&
                        guest_write_pod(impl, instance_or_null + meta.list_version_off, new_ver)) {
                        ++impl->stats.method_invokes;
                        if (out_result) out_result->kind = PROSCENIA_VAL_VOID;
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
            }
        }
    } else if (meta.fast_kind == Il2CppWireImpl::FastMethodKind::ListRefClear &&
               instance_or_null != 0u) {
        uint64_t items_arr = 0u;
        int32_t sz = 0;
        int32_t ver = 0;
        if (guest_read_pod(impl, instance_or_null + meta.list_items_off, items_arr) &&
            guest_read_pod(impl, instance_or_null + meta.list_size_off, sz) && sz >= 0 &&
            sz <= 4096 && guest_read_pod(impl, instance_or_null + meta.list_version_off, ver)) {
            if (sz > 0 && items_arr != 0u) {
                const size_t nbytes = static_cast<size_t>(sz) * 8u;
                static const uint8_t kZeros4K[4096] = {};
                uint64_t off = 0u;
                while (off < nbytes) {
                    const size_t chunk = std::min<size_t>(sizeof(kZeros4K), nbytes - off);
                    (void)guest_write(impl, items_arr + impl->cached_arr_hdr_size + off, kZeros4K,
                                      chunk);
                    off += chunk;
                }
            }
            const int32_t zero_sz = 0;
            const int32_t new_ver = ver + 1;
            if (guest_write_pod(impl, instance_or_null + meta.list_size_off, zero_sz) &&
                guest_write_pod(impl, instance_or_null + meta.list_version_off, new_ver)) {
                ++impl->stats.method_invokes;
                if (out_result) out_result->kind = PROSCENIA_VAL_VOID;
                return PROSCENIA_SCRIPT_OK;
            }
        }
    }
    uint64_t inst = instance_or_null;
    if (inst != 0u && meta.is_instance && meta.decl_is_valuetype) {
        inst = gcall1(impl, impl->exp.object_unbox, inst);
    }

    const uint32_t expected_argc = meta.param_count;
    const uint32_t use_argc = std::min(argc, expected_argc);

    // Acquire a pre-allocated nested guest frame slot when available (zero GuestAlloc / lock).
    struct InvokeDepthGuard {
        Il2CppWireImpl* impl;
        bool active;
        ~InvokeDepthGuard() {
            if (active && impl && impl->invoke_frame_depth > 0u) --impl->invoke_frame_depth;
        }
    };
    uint64_t exc_guest_addr = 0u;
    uint64_t params_guest_addr = 0u;
    uint64_t slab_guest_addr = 0u;
    bool using_prealloc = false;
    if (impl->invoke_frame_base != 0u && impl->invoke_frame_depth < Il2CppWireImpl::kInvokeFrameSlots &&
        expected_argc <= 8u) {
        const uint64_t slot_base =
            impl->invoke_frame_base +
            static_cast<uint64_t>(impl->invoke_frame_depth) * Il2CppWireImpl::kInvokeFrameStride;
        ++impl->invoke_frame_depth;
        exc_guest_addr = slot_base;
        params_guest_addr = (expected_argc > 0u) ? (slot_base + 8u) : 0u;
        slab_guest_addr = (expected_argc > 0u) ? (slot_base + 72u) : 0u;
        using_prealloc = true;
    }
    InvokeDepthGuard depth_guard{impl, using_prealloc};

    GuestAlloc g_exc;
    GuestAlloc g_params;
    GuestAlloc g_slab;
    struct InvokeByRefMirror {
        GuestAlloc guest_buf;
        void* host_ptr = nullptr;
        size_t size = 0u;
    };
    std::vector<InvokeByRefMirror> byref_mirrors;
    GuestAlloc g_nis_event_buf;
    if (expected_argc > 0u) {
        if (!using_prealloc) {
            g_params = GuestAlloc(impl, static_cast<uint64_t>(expected_argc) * 8u);
            g_slab = GuestAlloc(impl, static_cast<uint64_t>(expected_argc) * 16u);
            if (!g_params || !g_slab) {
                set_err(out_err, "failed to allocate guest parameter buffers");
                return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
            }
            params_guest_addr = g_params.addr;
            slab_guest_addr = g_slab.addr;
        }
        uint64_t param_ptrs_stack[16] = {};
        std::vector<uint64_t> param_ptrs_heap;
        uint64_t* param_ptrs = param_ptrs_stack;
        if (expected_argc > 16u) {
            param_ptrs_heap.assign(expected_argc, 0u);
            param_ptrs = param_ptrs_heap.data();
        }
        for (uint32_t i = 0; i < use_argc; ++i) {
            const auto& a = argv[i];
            const auto& pm = meta.params[i];
            const bool byref = pm.byref;
            const int et = pm.elem_type;
            const uint64_t slot_addr = slab_guest_addr + static_cast<uint64_t>(i) * 16u;

            if (byref) {
                if (a.kind != PROSCENIA_VAL_PTR || a.as.ptr == nullptr) {
                    param_ptrs[i] = 0u;
                    continue;
                }
                const uint64_t gp = translate_host_ptr_to_guest(impl, a.as.ptr);
                uint8_t probe = 0u;
                if (guest_read(impl, gp, &probe, 1u)) {
                    param_ptrs[i] = gp;
                } else {
                    const size_t sz = pm.byref_value_size;
                    GuestAlloc g_br(impl, sz);
                    if (g_br && guest_write(impl, g_br.addr, a.as.ptr, sz)) {
                        param_ptrs[i] = g_br.addr;
                        byref_mirrors.push_back(InvokeByRefMirror{std::move(g_br), a.as.ptr, sz});
                    } else {
                        param_ptrs[i] = gp;
                    }
                }
                continue;
            }
            switch (a.kind) {
                case PROSCENIA_VAL_BOOL: {
                    const int32_t b = a.as.b ? 1 : 0;
                    (void)guest_write_pod(impl, slot_addr, b);
                    param_ptrs[i] = slot_addr;
                    break;
                }
                case PROSCENIA_VAL_I32:
                    (void)guest_write_pod(impl, slot_addr, a.as.i32);
                    param_ptrs[i] = slot_addr;
                    break;
                case PROSCENIA_VAL_U32:
                    (void)guest_write_pod(impl, slot_addr, a.as.u32);
                    param_ptrs[i] = slot_addr;
                    break;
                case PROSCENIA_VAL_I64:
                    (void)guest_write_pod(impl, slot_addr, a.as.i64);
                    param_ptrs[i] = slot_addr;
                    break;
                case PROSCENIA_VAL_U64:
                    (void)guest_write_pod(impl, slot_addr, a.as.u64);
                    param_ptrs[i] = slot_addr;
                    break;
                case PROSCENIA_VAL_F32:
                    (void)guest_write_pod(impl, slot_addr, a.as.f32);
                    param_ptrs[i] = slot_addr;
                    break;
                case PROSCENIA_VAL_F64:
                    (void)guest_write_pod(impl, slot_addr, a.as.f64);
                    param_ptrs[i] = slot_addr;
                    break;
                case PROSCENIA_VAL_PTR: {
                    uint64_t gp = translate_host_ptr_to_guest(impl, a.as.ptr);
                    if (meta.is_nis_notify_update && i == 1u && a.as.ptr != nullptr) {
                        struct HostNativeEventBuf {
                            void* event_buffer;
                            int32_t event_count;
                            int32_t size_in_bytes;
                            int32_t capacity_in_bytes;
                        };
                        struct GuestNativeEventBuf {
                            uint64_t event_buffer;
                            int32_t event_count;
                            int32_t size_in_bytes;
                            int32_t capacity_in_bytes;
                            int32_t pad;
                        };
                        HostNativeEventBuf hnb{};
                        std::memcpy(&hnb, a.as.ptr, sizeof(hnb));
                        const size_t data_sz =
                            (hnb.event_buffer != nullptr && hnb.size_in_bytes > 0 &&
                             hnb.size_in_bytes <= 65536)
                                ? static_cast<size_t>(hnb.size_in_bytes)
                                : 0u;
                        const size_t cap_sz =
                            (hnb.capacity_in_bytes > 0 && hnb.capacity_in_bytes <= 65536)
                                ? std::max(data_sz, static_cast<size_t>(hnb.capacity_in_bytes))
                                : data_sz;
                        g_nis_event_buf = GuestAlloc(
                            impl, static_cast<uint64_t>(sizeof(GuestNativeEventBuf) + cap_sz));
                        if (g_nis_event_buf) {
                            const uint64_t g_data_addr =
                                (cap_sz > 0u) ? (g_nis_event_buf.addr + sizeof(GuestNativeEventBuf))
                                              : 0u;
                            if (data_sz > 0u) {
                                (void)guest_write(impl, g_data_addr, hnb.event_buffer, data_sz);
                            }
                            GuestNativeEventBuf gnb{};
                            gnb.event_buffer = g_data_addr;
                            gnb.event_count = hnb.event_count;
                            gnb.size_in_bytes = hnb.size_in_bytes;
                            gnb.capacity_in_bytes = static_cast<int32_t>(cap_sz);
                            (void)guest_write_pod(impl, g_nis_event_buf.addr, gnb);
                            gp = g_nis_event_buf.addr;
                        }
                    }
                    if (et == kElemI || et == kElemU) {
                        (void)guest_write_pod(impl, slot_addr, gp);
                        param_ptrs[i] = slot_addr;
                    } else {
                        param_ptrs[i] = gp;
                    }
                    break;
                }
                case PROSCENIA_VAL_OBJECT: {
                    if (a.as.obj != 0u && et == kElemValueType) {
                        param_ptrs[i] = gcall1(impl, impl->exp.object_unbox, a.as.obj);
                    } else {
                        param_ptrs[i] = a.as.obj;
                    }
                    break;
                }
                case PROSCENIA_VAL_UTF8_VIEW:
                    param_ptrs[i] =
                        a.as.utf8.data
                            ? guest_string_new(impl,
                                               std::string_view(a.as.utf8.data, a.as.utf8.length))
                            : 0u;
                    break;
                case PROSCENIA_VAL_VEC2:
                    (void)guest_write_pod(impl, slot_addr, a.as.v2);
                    param_ptrs[i] = slot_addr;
                    break;
                case PROSCENIA_VAL_VEC3:
                    (void)guest_write_pod(impl, slot_addr, a.as.v3);
                    param_ptrs[i] = slot_addr;
                    break;
                case PROSCENIA_VAL_VEC4:
                case PROSCENIA_VAL_QUAT:
                    (void)guest_write_pod(impl, slot_addr, a.as.v4);
                    param_ptrs[i] = slot_addr;
                    break;
                default:
                    param_ptrs[i] = 0u;
                    break;
            }
        }
        (void)guest_write(impl, params_guest_addr, param_ptrs,
                          static_cast<size_t>(expected_argc) * sizeof(uint64_t));
    }

    if (!using_prealloc) {
        g_exc = GuestAlloc(impl, 8u);
        if (!g_exc) {
            set_err(out_err, "failed to allocate guest exception slot");
            return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
        }
        exc_guest_addr = g_exc.addr;
    }
    const uint64_t zero = 0u;
    (void)guest_write_pod(impl, exc_guest_addr, zero);

    ++impl->stats.method_invokes;
    const bool prof_m = impl->prof_enabled && (impl->stats.method_invokes >= 300000u);
    const uint64_t prof_m_ret0 =
        (prof_m && impl->wire.retired_instructions) ? impl->wire.retired_instructions(impl->wh) : 0u;
    const auto prof_m_t0 =
        prof_m ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint64_t ret = 0u;
    std::string call_err;
    const uint64_t invoke_args[4] = {method_h, inst, params_guest_addr, exc_guest_addr};
    if (!call_guest_ex(impl, impl->exp.runtime_invoke, invoke_args, 4u, &ret, nullptr, 0u, nullptr,
                       &call_err)) {
        for (const auto& bm : byref_mirrors) {
            if (bm.guest_buf && bm.host_ptr && bm.size > 0u) {
                (void)guest_read(impl, bm.guest_buf.addr, bm.host_ptr, bm.size);
            }
        }
        set_err(out_err, std::string("il2cpp_runtime_invoke failed: ") + call_err);
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    for (const auto& bm : byref_mirrors) {
        if (bm.guest_buf && bm.host_ptr && bm.size > 0u) {
            (void)guest_read(impl, bm.guest_buf.addr, bm.host_ptr, bm.size);
        }
    }
    if (prof_m) {
        const uint64_t dt = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - prof_m_t0)
                .count());
        const uint64_t ret1 =
            impl->wire.retired_instructions ? impl->wire.retired_instructions(impl->wh) : 0u;
        auto& pe = impl->prof_steady_methods[method_h];
        ++pe.count;
        pe.total_ns += dt;
        pe.retired += (ret1 - prof_m_ret0);
    }

    uint64_t exc_addr = 0u;
    (void)guest_read_pod(impl, exc_guest_addr, exc_addr);
    if (exc_addr != 0u) {
        static const bool trace_exc_ring = []() {
            const char* e = std::getenv("PROSCENIA_WIRE_TRACE_EXC_RING");
            return e && e[0] == '1';
        }();
        if (trace_exc_ring) {
            std::fprintf(stderr, "[IL2CPP-WIRE-EXC-RING] recent icalls:");
            for (uint32_t k = 0; k < 16u; ++k) {
                const char* s = impl->recent_icalls[(impl->recent_icall_cursor + k) & 15u];
                if (s) std::fprintf(stderr, " %s |", s);
            }
            std::fprintf(stderr, "\n");
        }
        format_guest_exception(impl, exc_addr, "il2cpp-wire runtime_invoke exception", out_err);
        return PROSCENIA_SCRIPT_ERR_EXCEPTION;
    }

    if (out_result) {
        out_result->kind = PROSCENIA_VAL_VOID;
        const int ret_et = meta.ret_elem_type;
        if (ret_et == kElemVoid) {
            out_result->kind = PROSCENIA_VAL_VOID;
        } else if (ret == 0u) {
            out_result->kind = PROSCENIA_VAL_OBJECT;
            out_result->as.obj = PROSCENIA_VM_HANDLE_NULL;
        } else if (ret_et == kElemBoolean) {
            uint8_t b = 0u;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, b);
            out_result->kind = PROSCENIA_VAL_BOOL;
            out_result->as.b = b ? 1 : 0;
        } else if (ret_et == kElemI1) {
            int8_t v = 0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_I32;
            out_result->as.i32 = v;
        } else if (ret_et == kElemU1) {
            uint8_t v = 0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_U32;
            out_result->as.u32 = v;
        } else if (ret_et == kElemI2) {
            int16_t v = 0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_I32;
            out_result->as.i32 = v;
        } else if (ret_et == kElemU2 || ret_et == kElemChar) {
            uint16_t v = 0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_I32;
            out_result->as.i32 = v;
        } else if (ret_et == kElemI4) {
            int32_t v = 0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_I32;
            out_result->as.i32 = v;
        } else if (ret_et == kElemU4) {
            uint32_t v = 0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_U32;
            out_result->as.u32 = v;
        } else if (ret_et == kElemI8) {
            int64_t v = 0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_I64;
            out_result->as.i64 = v;
        } else if (ret_et == kElemU8) {
            uint64_t v = 0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_U64;
            out_result->as.u64 = v;
        } else if (ret_et == kElemR4) {
            float v = 0.0f;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_F32;
            out_result->as.f32 = v;
        } else if (ret_et == kElemR8) {
            double v = 0.0;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, v);
            out_result->kind = PROSCENIA_VAL_F64;
            out_result->as.f64 = v;
        } else if (ret_et == kElemI || ret_et == kElemU || ret_et == kElemPtr) {
            uint64_t p = 0u;
            (void)guest_read_pod(impl, ret + impl->cached_obj_hdr_size, p);
            out_result->kind = PROSCENIA_VAL_PTR;
            out_result->as.ptr = translate_guest_ptr_to_host(impl, p);
        } else if (ret_et == kElemValueType) {
            const uint64_t raw = ret + impl->cached_obj_hdr_size;
            if (meta.ret_is_enum) {
                int32_t v = 0;
                (void)guest_read_pod(impl, raw, v);
                out_result->kind = PROSCENIA_VAL_I32;
                out_result->as.i32 = v;
            } else if (meta.ret_unity_kind == Il2CppWireImpl::RetUnityKind::Vec2) {
                out_result->kind = PROSCENIA_VAL_VEC2;
                (void)guest_read_pod(impl, raw, out_result->as.v2);
                return PROSCENIA_SCRIPT_OK;
            } else if (meta.ret_unity_kind == Il2CppWireImpl::RetUnityKind::Vec3) {
                out_result->kind = PROSCENIA_VAL_VEC3;
                (void)guest_read_pod(impl, raw, out_result->as.v3);
                return PROSCENIA_SCRIPT_OK;
            } else if (meta.ret_unity_kind == Il2CppWireImpl::RetUnityKind::Vec4) {
                out_result->kind = PROSCENIA_VAL_VEC4;
                (void)guest_read_pod(impl, raw, out_result->as.v4);
                return PROSCENIA_SCRIPT_OK;
            } else if (meta.ret_unity_kind == Il2CppWireImpl::RetUnityKind::Quat) {
                out_result->kind = PROSCENIA_VAL_QUAT;
                (void)guest_read_pod(impl, raw, out_result->as.v4);
                return PROSCENIA_SCRIPT_OK;
            } else {
                out_result->kind = PROSCENIA_VAL_OBJECT;
                pin_recent_guest_object(impl, ret);
                out_result->as.obj = ret;
            }
        } else {
            out_result->kind = PROSCENIA_VAL_OBJECT;
            pin_recent_guest_object(impl, ret);
            out_result->as.obj = ret;
        }
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_collect_garbage(proscenia_script_host_t* host, int32_t full) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    (void)gcall1(impl, impl->exp.gc_collect, full ? 2u : 0u);
    ++impl->stats.gc_collections;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_get_stats(proscenia_script_host_t* host,
                                         proscenia_script_stats_t* out_stats) {
    auto* impl = get_impl(host);
    if (!impl || !out_stats) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (impl->initialized && impl->exp.gc_get_used_size != 0u) {
        impl->stats.managed_heap_bytes = gcall0(impl, impl->exp.gc_get_used_size);
    }
    *out_stats = impl->stats;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_attach_thread(proscenia_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || impl->exp.thread_attach == 0u || impl->domain_addr == 0u) {
        return PROSCENIA_SCRIPT_OK;
    }
    (void)gcall1(impl, impl->exp.thread_attach, impl->domain_addr);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_detach_thread(proscenia_script_host_t* host) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || impl->exp.thread_detach == 0u ||
        impl->exp.thread_current == 0u) {
        return PROSCENIA_SCRIPT_OK;
    }
    if (const uint64_t th = gcall0(impl, impl->exp.thread_current)) {
        (void)gcall1(impl, impl->exp.thread_detach, th);
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_set_field_ptr(proscenia_script_host_t* host,
                                             proscenia_vm_object_t obj,
                                             const char* field_name_utf8, void* ptr_value) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t klass = fast_object_get_class(impl, obj);
    const uint64_t f = find_field_recursive(impl, klass, field_name_utf8);
    if (f == 0u) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;

    const uint64_t guest_val = (ptr_value == nullptr)
                                   ? 0u
                                   : ((std::strcmp(field_name_utf8, "m_CachedPtr") == 0)
                                          ? map_cached_ptr_to_guest(impl, ptr_value)
                                          : translate_host_ptr_to_guest(impl, ptr_value));
    const auto fi = cached_field_info(impl, f);
    if (!fi.is_static && fi.offset >= impl->cached_obj_hdr_size && fi.byte_size == 8u) {
        if (guest_write_pod(impl, obj + fi.offset, guest_val)) {
            return PROSCENIA_SCRIPT_OK;
        }
    }
    GuestAlloc g_val(impl, 8u);
    if (!g_val) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    (void)guest_write_pod(impl, g_val.addr, guest_val);
    (void)gcall3(impl, impl->exp.field_set_value, obj, f, g_val.addr);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_get_field_ptr(proscenia_script_host_t* host,
                                             proscenia_vm_object_t obj,
                                             const char* field_name_utf8, void** out_ptr_value) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8 ||
        !out_ptr_value) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const bool is_cached_ptr =
        (field_name_utf8[0] == 'm' && std::strcmp(field_name_utf8, "m_CachedPtr") == 0);
    if (is_cached_ptr && impl->fast_obj_klass_verified && impl->cached_obj_hdr_size == 16u) {
        // Fast single-read path: read klass (offset 0) + m_CachedPtr (offset 16) in one guest_read.
        uint64_t words[3] = {};
        if (guest_read(impl, obj, words, sizeof(words))) {
            const uint64_t klass = words[0];
            uint64_t off = 0u;
            bool found = false;
            void* translated = nullptr;
            {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                if (auto it = impl->cached_ptr_offset_by_class.find(klass);
                    it != impl->cached_ptr_offset_by_class.end()) {
                    off = it->second;
                    found = true;
                    if (off == 16u) {
                        const uint64_t raw = words[2];
                        if (raw != 0u) {
                            auto pit = impl->guest_to_host_ptr.find(raw);
                            translated = (pit != impl->guest_to_host_ptr.end())
                                             ? pit->second
                                             : reinterpret_cast<void*>(static_cast<uintptr_t>(raw));
                        }
                    }
                }
            }
            if (found) {
                if (off == 0u) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
                if (off == 16u) {
                    *out_ptr_value = translated;
                    return PROSCENIA_SCRIPT_OK;
                }
                uint64_t raw = 0u;
                if (guest_read_pod(impl, obj + off, raw)) {
                    *out_ptr_value = translate_guest_ptr_to_host(impl, raw);
                    return PROSCENIA_SCRIPT_OK;
                }
            }
        }
    }
    const uint64_t klass = fast_object_get_class(impl, obj);
    if (is_cached_ptr) {
        uint64_t off = 0u;
        bool found = false;
        {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            if (auto it = impl->cached_ptr_offset_by_class.find(klass);
                it != impl->cached_ptr_offset_by_class.end()) {
                off = it->second;
                found = true;
            }
        }
        if (found) {
            if (off == 0u) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            uint64_t raw = 0u;
            if (guest_read_pod(impl, obj + off, raw)) {
                *out_ptr_value = translate_guest_ptr_to_host(impl, raw);
                return PROSCENIA_SCRIPT_OK;
            }
        }
    }
    const uint64_t f = find_field_recursive(impl, klass, field_name_utf8);
    if (f == 0u) {
        if (is_cached_ptr) {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            impl->cached_ptr_offset_by_class.emplace(klass, 0u);
        }
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }

    const auto fi = cached_field_info(impl, f);
    if (!fi.is_static && fi.offset >= impl->cached_obj_hdr_size && fi.byte_size == 8u) {
        if (is_cached_ptr) {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            impl->cached_ptr_offset_by_class.emplace(klass, fi.offset);
        }
        uint64_t raw = 0u;
        if (guest_read_pod(impl, obj + fi.offset, raw)) {
            *out_ptr_value = translate_guest_ptr_to_host(impl, raw);
            return PROSCENIA_SCRIPT_OK;
        }
    }
    GuestAlloc g_val(impl, 8u);
    if (!g_val) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    const uint64_t zero = 0u;
    (void)guest_write_pod(impl, g_val.addr, zero);
    (void)gcall3(impl, impl->exp.field_get_value, obj, f, g_val.addr);
    uint64_t raw = 0u;
    (void)guest_read_pod(impl, g_val.addr, raw);
    *out_ptr_value = translate_guest_ptr_to_host(impl, raw);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_create_byte_array(proscenia_script_host_t* host, const uint8_t* data,
                                                 size_t length, proscenia_vm_object_t* out_array,
                                                 proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || impl->cls_byte == 0u || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp-wire create_byte_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t arr = gcall2(impl, impl->exp.array_new, impl->cls_byte, length);
    if (arr == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    pin_recent_guest_object(impl, arr);
    if (data && length > 0u) {
        (void)guest_write(impl, arr + impl->cached_arr_hdr_size, data, length);
    }
    *out_array = arr;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_create_object_from_type(proscenia_script_host_t* host,
                                                       proscenia_vm_object_t system_type_obj,
                                                       proscenia_vm_object_t* out_object,
                                                       proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || system_type_obj == PROSCENIA_VM_HANDLE_NULL || !out_object) {
        set_err(out_err, "invalid arguments to il2cpp-wire create_object_from_type");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t klass = cached_class_from_system_type(impl, system_type_obj);
    if (klass == 0u) {
        set_err(out_err, "il2cpp_class_from_system_type returned null");
        return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    }
    const uint64_t obj = gcall1(impl, impl->exp.object_new, klass);
    if (obj == 0u) {
        set_err(out_err, "il2cpp_object_new returned null");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    pin_recent_guest_object(impl, obj);
    if (impl->exp.runtime_object_init_exception != 0u) {
        GuestAlloc g_exc(impl, 8u);
        if (g_exc) {
            const uint64_t zero = 0u;
            (void)guest_write_pod(impl, g_exc.addr, zero);
            (void)gcall2(impl, impl->exp.runtime_object_init_exception, obj, g_exc.addr);
            uint64_t exc_addr = 0u;
            (void)guest_read_pod(impl, g_exc.addr, exc_addr);
            if (exc_addr != 0u) {
                format_guest_exception(impl, exc_addr, "ctor exception in create_object_from_type",
                                       out_err);
                return PROSCENIA_SCRIPT_ERR_EXCEPTION;
            }
        }
    }
    *out_object = obj;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_set_field_object(proscenia_script_host_t* host,
                                                proscenia_vm_object_t obj,
                                                const char* field_name_utf8,
                                                proscenia_vm_object_t value_obj) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t klass = fast_object_get_class(impl, obj);
    const uint64_t f = find_field_recursive(impl, klass, field_name_utf8);
    if (f == 0u) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    if (impl->fast_direct_ref_write_verified) {
        const auto fi = cached_field_info(impl, f);
        if (!fi.is_static && fi.offset >= impl->cached_obj_hdr_size && fi.byte_size == 8u) {
            if (guest_write_pod(impl, obj + fi.offset, value_obj)) {
                return PROSCENIA_SCRIPT_OK;
            }
        }
    }
    (void)gcall3(impl, impl->exp.field_set_value_object, obj, f, value_obj);
    return PROSCENIA_SCRIPT_OK;
}

void guest_write_ref_slot(Il2CppWireImpl* impl, uint64_t owner_obj, uint64_t slot_addr,
                          uint64_t value_obj) {
    if (value_obj == 0u || impl->fast_direct_ref_write_verified ||
        impl->exp.gc_wbarrier_set_field == 0u) {
        (void)guest_write_pod(impl, slot_addr, value_obj);
    } else {
        (void)gcall3(impl, impl->exp.gc_wbarrier_set_field, owner_obj, slot_addr, value_obj);
    }
}

proscenia_script_status_t il2w_create_string_array(proscenia_script_host_t* host,
                                                   const proscenia_utf8_view_t* items, size_t count,
                                                   proscenia_vm_object_t* out_array,
                                                   proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || impl->cls_string == 0u || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp-wire create_string_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t arr = gcall2(impl, impl->exp.array_new, impl->cls_string, count);
    if (arr == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    ScopedWireGcPin arr_pin(impl, arr);
    const uint64_t base = arr + impl->cached_arr_hdr_size;
    for (size_t i = 0; i < count; ++i) {
        const std::string_view sv =
            (items && items[i].data) ? std::string_view(items[i].data, items[i].length)
                                     : std::string_view{};
        const uint64_t s = guest_string_new(impl, sv);
        guest_write_ref_slot(impl, arr, base + i * 8u, s);
    }
    pin_recent_guest_object(impl, arr);
    *out_array = arr;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_get_gc_handle_intptr(proscenia_script_host_t* host,
                                                    proscenia_vm_gc_handle_t handle,
                                                    void** out_intptr) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_intptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if ((handle & Il2CppWireImpl::kHostStrongHandleTag) != 0u) {
        const uint64_t raw_idx = handle & ~Il2CppWireImpl::kHostStrongHandleTag;
        uint64_t obj = 0u;
        {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            if (raw_idx >= impl->host_strong_slots.size() ||
                !impl->host_strong_slots[raw_idx].alive) {
                *out_intptr = nullptr;
                return PROSCENIA_SCRIPT_OK;
            }
            auto& s = impl->host_strong_slots[raw_idx];
            if (s.real_gchandle != 0u) {
                *out_intptr = reinterpret_cast<void*>(static_cast<uintptr_t>(s.real_gchandle));
                return PROSCENIA_SCRIPT_OK;
            }
            obj = s.obj;
        }
        const uint64_t real_gh = gcall2(impl, impl->exp.gchandle_new, obj, 0u);
        if (real_gh == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
        {
            std::lock_guard<std::recursive_mutex> lock(impl->mu);
            if (raw_idx < impl->host_strong_slots.size() &&
                impl->host_strong_slots[raw_idx].alive &&
                impl->host_strong_slots[raw_idx].real_gchandle == 0u) {
                impl->host_strong_slots[raw_idx].real_gchandle = real_gh;
                *out_intptr = reinterpret_cast<void*>(static_cast<uintptr_t>(real_gh));
                return PROSCENIA_SCRIPT_OK;
            }
            if (raw_idx < impl->host_strong_slots.size() &&
                impl->host_strong_slots[raw_idx].real_gchandle != 0u) {
                const uint64_t existing = impl->host_strong_slots[raw_idx].real_gchandle;
                (void)gcall1(impl, impl->exp.gchandle_free, real_gh);
                *out_intptr = reinterpret_cast<void*>(static_cast<uintptr_t>(existing));
                return PROSCENIA_SCRIPT_OK;
            }
        }
        (void)gcall1(impl, impl->exp.gchandle_free, real_gh);
        *out_intptr = nullptr;
        return PROSCENIA_SCRIPT_OK;
    }
    *out_intptr = reinterpret_cast<void*>(static_cast<uintptr_t>(handle));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_is_instance_of_type(proscenia_script_host_t* host,
                                                   proscenia_vm_object_t obj,
                                                   proscenia_vm_object_t system_type_obj,
                                                   int32_t* out_is_instance) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_is_instance) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    *out_is_instance = 0;
    if (obj == PROSCENIA_VM_HANDLE_NULL || system_type_obj == PROSCENIA_VM_HANDLE_NULL) {
        return PROSCENIA_SCRIPT_OK;
    }
    const uint64_t target_cls = cached_class_from_system_type(impl, system_type_obj);
    const uint64_t obj_cls = fast_object_get_class(impl, obj);
    if (guest_class_is_assignable_from(impl, target_cls, obj_cls)) {
        *out_is_instance = 1;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_get_object_class(proscenia_script_host_t* host,
                                                proscenia_vm_object_t obj,
                                                proscenia_vm_class_t* out_class) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !out_class) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t k = fast_object_get_class(impl, obj);
    if (k == 0u) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
    *out_class = k;
    return PROSCENIA_SCRIPT_OK;
}

bool is_unity_builtin_serializable_type(Il2CppWireImpl* impl, uint64_t k) {
    if (!impl || k == 0u) return false;
    if (cached_class_ns(impl, k) != "UnityEngine") return false;
    const std::string& nm = cached_class_name(impl, k);
    return nm == "Vector2" || nm == "Vector3" || nm == "Vector4" || nm == "Quaternion" ||
           nm == "Color" || nm == "Color32" || nm == "Rect" || nm == "RectInt" ||
           nm == "RectOffset" || nm == "Vector2Int" || nm == "Vector3Int" || nm == "LayerMask" ||
           nm == "Bounds" || nm == "BoundsInt" || nm == "Matrix4x4" || nm == "Hash128" ||
           nm == "AnimationCurve" || nm == "Gradient" || nm == "Keyframe" ||
           nm == "GradientColorKey" || nm == "GradientAlphaKey";
}

bool is_non_serializable_user_type(Il2CppWireImpl* impl, uint64_t k) {
    if (!impl || k == 0u) return true;
    if (guest_class_is_interface(impl, k)) return true;
    for (uint64_t p = k; p != 0u; p = cached_class_parent(impl, p)) {
        if (cached_class_ns(impl, p) == "System") {
            const std::string& pnm = cached_class_name(impl, p);
            if (pnm == "Delegate" || pnm == "MulticastDelegate") return true;
        }
    }
    if (impl->cls_unity_object != 0u &&
        guest_class_is_assignable_from(impl, impl->cls_unity_object, k)) {
        return false;
    }
    if (is_unity_builtin_serializable_type(impl, k)) return false;
    const std::string& ns = cached_class_ns(impl, k);
    if (ns == "System.Collections.Generic" || ns == "System.Collections") return true;
    if (impl->exp.class_get_flags != 0u) {
        const int32_t fl = static_cast<int32_t>(
            static_cast<uint32_t>(gcall1(impl, impl->exp.class_get_flags, k)));
        if ((fl & 0x2000) == 0) return true;
    }
    return false;
}

proscenia_field_kind_t map_guest_field_type(Il2CppWireImpl* impl, uint64_t ft,
                                            proscenia_field_kind_t& out_elem_kind,
                                            uint32_t& out_scalar_size,
                                            proscenia_vm_class_t& out_val_cls) {
    out_elem_kind = PROSCENIA_FIELD_UNSUPPORTED;
    out_scalar_size = 0u;
    out_val_cls = PROSCENIA_VM_HANDLE_NULL;
    if (!impl || ft == 0u) return PROSCENIA_FIELD_UNSUPPORTED;

    const int et =
        static_cast<int>(static_cast<int32_t>(gcall1(impl, impl->exp.type_get_type, ft)));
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
            const uint64_t vk = gcall1(impl, impl->exp.class_from_il2cpp_type, ft);
            if (vk == 0u) return PROSCENIA_FIELD_UNSUPPORTED;
            if (guest_class_is_enum(impl, vk)) {
                const uint64_t bt = gcall1(impl, impl->exp.class_enum_basetype, vk);
                return bt ? map_guest_field_type(impl, bt, out_elem_kind, out_scalar_size,
                                                 out_val_cls)
                          : PROSCENIA_FIELD_I32;
            }
            if (is_non_serializable_user_type(impl, vk)) return PROSCENIA_FIELD_UNSUPPORTED;
            const int32_t sz = guest_class_value_size(impl, vk);
            out_scalar_size = static_cast<uint32_t>(std::max(0, sz));
            out_val_cls = vk;
            return PROSCENIA_FIELD_SERIALIZABLE_VALUE;
        }
        case kElemClass: {
            const uint64_t ck = gcall1(impl, impl->exp.class_from_il2cpp_type, ft);
            if (ck == 0u) return PROSCENIA_FIELD_UNSUPPORTED;
            out_val_cls = ck;
            if (impl->cls_unity_object != 0u &&
                guest_class_is_assignable_from(impl, impl->cls_unity_object, ck)) {
                return PROSCENIA_FIELD_UNITY_OBJECT;
            }
            if (is_non_serializable_user_type(impl, ck)) return PROSCENIA_FIELD_UNSUPPORTED;
            return PROSCENIA_FIELD_SERIALIZABLE_CLASS;
        }
        case kElemSzArray: {
            const uint64_t ak = gcall1(impl, impl->exp.class_from_il2cpp_type, ft);
            const uint64_t ek = ak ? gcall1(impl, impl->exp.class_get_element_class, ak) : 0u;
            if (ek == 0u) return PROSCENIA_FIELD_UNSUPPORTED;
            proscenia_field_kind_t dummy_e = PROSCENIA_FIELD_UNSUPPORTED;
            uint32_t dummy_sz = 0u;
            proscenia_vm_class_t ek_cls = PROSCENIA_VM_HANDLE_NULL;
            out_elem_kind = map_guest_field_type(
                impl, gcall1(impl, impl->exp.class_get_type, ek), dummy_e, dummy_sz, ek_cls);
            if (out_elem_kind == PROSCENIA_FIELD_UNSUPPORTED) return PROSCENIA_FIELD_UNSUPPORTED;
            out_val_cls = ek;
            out_scalar_size = dummy_sz;
            return PROSCENIA_FIELD_ARRAY;
        }
        case kElemGenericInst: {
            const uint64_t gk = gcall1(impl, impl->exp.class_from_il2cpp_type, ft);
            if (gk == 0u) return PROSCENIA_FIELD_UNSUPPORTED;
            if (cached_class_ns(impl, gk) == "System.Collections.Generic" &&
                cached_class_name(impl, gk) == "List`1") {
                GuestAlloc g_items_name = guest_alloc_cstr(impl, "_items");
                const uint64_t f_items =
                    g_items_name ? gcall2(impl, impl->exp.class_get_field_from_name, gk,
                                          g_items_name.addr)
                                 : 0u;
                const uint64_t it = f_items ? gcall1(impl, impl->exp.field_get_type, f_items) : 0u;
                const uint64_t ak = it ? gcall1(impl, impl->exp.class_from_il2cpp_type, it) : 0u;
                const uint64_t ek = ak ? gcall1(impl, impl->exp.class_get_element_class, ak) : 0u;
                if (ek != 0u) {
                    proscenia_field_kind_t dummy_e = PROSCENIA_FIELD_UNSUPPORTED;
                    uint32_t dummy_sz = 0u;
                    proscenia_vm_class_t ek_cls = PROSCENIA_VM_HANDLE_NULL;
                    out_elem_kind = map_guest_field_type(
                        impl, gcall1(impl, impl->exp.class_get_type, ek), dummy_e, dummy_sz,
                        ek_cls);
                    if (out_elem_kind == PROSCENIA_FIELD_UNSUPPORTED) {
                        return PROSCENIA_FIELD_UNSUPPORTED;
                    }
                    out_val_cls = ek;
                    out_scalar_size = dummy_sz;
                    return PROSCENIA_FIELD_LIST;
                }
                return PROSCENIA_FIELD_UNSUPPORTED;
            }
            if (is_non_serializable_user_type(impl, gk)) return PROSCENIA_FIELD_UNSUPPORTED;
            out_val_cls = gk;
            return guest_class_is_valuetype(impl, gk) ? PROSCENIA_FIELD_SERIALIZABLE_VALUE
                                                      : PROSCENIA_FIELD_SERIALIZABLE_CLASS;
        }
        default:
            return PROSCENIA_FIELD_UNSUPPORTED;
    }
}

proscenia_script_status_t il2w_get_serializable_fields(proscenia_script_host_t* host,
                                                       proscenia_vm_class_t klass_h,
                                                       proscenia_field_desc_t* out_fields,
                                                       size_t max_fields, size_t* out_count) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || klass_h == PROSCENIA_VM_HANDLE_NULL || !out_count) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }

    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (auto cit = impl->serializable_fields_cache.find(klass_h);
            cit != impl->serializable_fields_cache.end()) {
            const auto& cached = cit->second;
            const size_t n = std::min(cached.size(), max_fields);
            if (out_fields && n > 0u) {
                std::memcpy(out_fields, cached.data(), n * sizeof(proscenia_field_desc_t));
            }
            *out_count = cached.size();
            return PROSCENIA_SCRIPT_OK;
        }
    }

    std::vector<uint64_t> chain;
    for (uint64_t c = klass_h; c != 0u; c = cached_class_parent(impl, c)) {
        const std::string& ns = cached_class_ns(impl, c);
        const std::string& nm = cached_class_name(impl, c);
        if (ns == "System" && (nm == "Object" || nm == "ValueType")) break;
        if (ns == "UnityEngine" && (nm == "Object" || nm == "Component" || nm == "Behaviour" ||
                                    nm == "MonoBehaviour" || nm == "ScriptableObject")) {
            break;
        }
        chain.push_back(c);
    }

    std::vector<proscenia_field_desc_t> collected;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const uint64_t c = *it;
        const std::string& cns = cached_class_ns(impl, c);
        const std::string& cnm = cached_class_name(impl, c);
        const bool is_builtin_fields =
            (cns == "UnityEngine") &&
            (cnm == "Rect" || cnm == "RectInt" || cnm == "Vector2Int" || cnm == "Vector3Int" ||
             cnm == "LayerMask" || cnm == "Bounds" || cnm == "BoundsInt");

        GuestAlloc g_iter(impl, 8u);
        if (!g_iter) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
        const uint64_t zero = 0u;
        (void)guest_write_pod(impl, g_iter.addr, zero);
        while (uint64_t f = gcall2(impl, impl->exp.class_get_fields, c, g_iter.addr)) {
            const int flags = static_cast<int>(
                static_cast<int32_t>(gcall1(impl, impl->exp.field_get_flags, f)));
            if ((flags & (0x10 | 0x40 | 0x20 | 0x80)) != 0) continue;
            const bool is_public = ((flags & 0x07) == 0x06);
            const bool has_sf =
                impl->exp.field_has_attribute != 0u && impl->cls_serialize_field != 0u &&
                ((gcall2(impl, impl->exp.field_has_attribute, f, impl->cls_serialize_field) &
                  0xFFu) != 0u);
            const bool has_sr =
                impl->exp.field_has_attribute != 0u && impl->cls_serialize_ref != 0u &&
                ((gcall2(impl, impl->exp.field_has_attribute, f, impl->cls_serialize_ref) &
                  0xFFu) != 0u);
            if (!is_builtin_fields && !is_public && !has_sf && !has_sr) continue;

            proscenia_field_kind_t elem_kind = PROSCENIA_FIELD_UNSUPPORTED;
            uint32_t scalar_size = 0u;
            proscenia_vm_class_t val_cls = PROSCENIA_VM_HANDLE_NULL;
            proscenia_field_kind_t kind = PROSCENIA_FIELD_UNSUPPORTED;
            const uint64_t ft = gcall1(impl, impl->exp.field_get_type, f);
            if (has_sr && ft != 0u) {
                const int et = static_cast<int>(
                    static_cast<int32_t>(gcall1(impl, impl->exp.type_get_type, ft)));
                if (et == kElemSzArray) {
                    const uint64_t ak = gcall1(impl, impl->exp.class_from_il2cpp_type, ft);
                    kind = PROSCENIA_FIELD_ARRAY;
                    elem_kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                    val_cls = ak ? gcall1(impl, impl->exp.class_get_element_class, ak) : 0u;
                } else {
                    const uint64_t fk = gcall1(impl, impl->exp.class_from_il2cpp_type, ft);
                    if (fk != 0u && cached_class_ns(impl, fk) == "System.Collections.Generic" &&
                        cached_class_name(impl, fk) == "List`1") {
                        GuestAlloc g_inm = guest_alloc_cstr(impl, "_items");
                        const uint64_t fi =
                            g_inm ? gcall2(impl, impl->exp.class_get_field_from_name, fk,
                                           g_inm.addr)
                                  : 0u;
                        const uint64_t it2 = fi ? gcall1(impl, impl->exp.field_get_type, fi) : 0u;
                        const uint64_t ak =
                            it2 ? gcall1(impl, impl->exp.class_from_il2cpp_type, it2) : 0u;
                        kind = PROSCENIA_FIELD_LIST;
                        elem_kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                        val_cls = ak ? gcall1(impl, impl->exp.class_get_element_class, ak) : 0u;
                    } else {
                        kind = PROSCENIA_FIELD_SERIALIZABLE_CLASS;
                        val_cls = fk;
                    }
                }
            } else {
                kind = map_guest_field_type(impl, ft, elem_kind, scalar_size, val_cls);
            }
            if (kind == PROSCENIA_FIELD_UNSUPPORTED) continue;

            uint32_t fid = 0u;
            const char* stable_name = nullptr;
            {
                std::lock_guard<std::recursive_mutex> lock(impl->mu);
                if (auto fit = impl->field_id_by_addr.find(f); fit != impl->field_id_by_addr.end()) {
                    fid = fit->second;
                    stable_name = impl->field_names[fid - 1u]->c_str();
                } else {
                    const uint64_t nm_ptr = gcall1(impl, impl->exp.field_get_name, f);
                    auto nm_str = std::make_unique<std::string>(guest_read_cstr(impl, nm_ptr));
                    stable_name = nm_str->c_str();
                    impl->field_defs.push_back(f);
                    impl->field_names.push_back(std::move(nm_str));
                    fid = static_cast<uint32_t>(impl->field_defs.size());
                    impl->field_id_by_addr.emplace(f, fid);
                }
            }
            collected.push_back(proscenia_field_desc_t{
                stable_name,
                fid,
                has_sr ? 1u : 0u,
                kind,
                elem_kind,
                scalar_size,
                val_cls,
            });
        }
    }
    const size_t n = std::min(collected.size(), max_fields);
    if (out_fields && n > 0u) {
        std::memcpy(out_fields, collected.data(), n * sizeof(proscenia_field_desc_t));
    }
    *out_count = collected.size();
    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    impl->serializable_fields_cache.emplace(klass_h, std::move(collected));
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_set_field_data(proscenia_script_host_t* host,
                                              proscenia_vm_object_t obj, uint32_t field_id,
                                              proscenia_field_kind_t kind, const void* data_ptr,
                                              size_t data_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0u) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    uint64_t f = 0u;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (field_id > impl->field_defs.size()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        f = impl->field_defs[field_id - 1u];
    }
    if (f == 0u) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    auto write_ref_field = [&](uint64_t target, uint64_t field, uint64_t val) {
        const uint64_t off = cached_field_offset(impl, field);
        guest_write_ref_slot(impl, target, target + off, val);
    };

    if (kind == PROSCENIA_FIELD_STRING) {
        uint64_t s = 0u;
        if (data_ptr && data_size >= sizeof(proscenia_utf8_view_t)) {
            const auto* uv = static_cast<const proscenia_utf8_view_t*>(data_ptr);
            s = guest_string_new(impl, uv->data ? std::string_view(uv->data, uv->length)
                                                : std::string_view{});
        } else {
            s = guest_string_new(impl, "");
        }
        write_ref_field(obj, f, s);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_UNITY_OBJECT || kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
        proscenia_vm_object_t vo_h = PROSCENIA_VM_HANDLE_NULL;
        if (data_ptr && data_size >= sizeof(vo_h)) {
            std::memcpy(&vo_h, data_ptr, sizeof(vo_h));
        }
        write_ref_field(obj, f, vo_h);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
        proscenia_vm_object_t boxed_h = PROSCENIA_VM_HANDLE_NULL;
        if (data_ptr && data_size >= sizeof(boxed_h)) {
            std::memcpy(&boxed_h, data_ptr, sizeof(boxed_h));
        }
        if (boxed_h != PROSCENIA_VM_HANDLE_NULL) {
            const auto fi = cached_field_info(impl, f);
            if (!fi.is_static && fi.offset >= impl->cached_obj_hdr_size && fi.byte_size > 0u &&
                fi.byte_size <= 256u && impl->fast_direct_ref_write_verified) {
                uint8_t tmp[256];
                if (guest_read(impl, boxed_h + impl->cached_obj_hdr_size, tmp, fi.byte_size) &&
                    guest_write(impl, obj + fi.offset, tmp, fi.byte_size)) {
                    return PROSCENIA_SCRIPT_OK;
                }
            }
            const uint64_t unboxed = gcall1(impl, impl->exp.object_unbox, boxed_h);
            (void)gcall3(impl, impl->exp.field_set_value, obj, f, unboxed);
        }
        return PROSCENIA_SCRIPT_OK;
    }
    if (data_ptr && data_size > 0u) {
        const uint64_t off = cached_field_offset(impl, f);
        if (off >= impl->cached_obj_hdr_size && guest_write(impl, obj + off, data_ptr, data_size)) {
            return PROSCENIA_SCRIPT_OK;
        }
        GuestAlloc g_val(impl, data_size);
        if (!g_val) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
        (void)guest_write(impl, g_val.addr, data_ptr, data_size);
        (void)gcall3(impl, impl->exp.field_set_value, obj, f, g_val.addr);
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_set_field_list_or_array(
    proscenia_script_host_t* host, proscenia_vm_object_t obj, uint32_t field_id,
    proscenia_field_kind_t container_kind, proscenia_vm_class_t elem_class_h,
    proscenia_field_kind_t elem_kind, const proscenia_value_t* elements, size_t element_count) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0u) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    uint64_t f = 0u;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (field_id > impl->field_defs.size()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        f = impl->field_defs[field_id - 1u];
    }
    if (f == 0u) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    uint64_t elem_klass = elem_class_h;
    if (elem_klass == 0u) {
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
    if (elem_klass == 0u) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    ScopedWireGcPin obj_pin(impl, obj);
    const uint64_t arr = gcall2(impl, impl->exp.array_new, elem_klass, element_count);
    if (arr == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    ScopedWireGcPin arr_pin(impl, arr);
    pin_recent_guest_object(impl, arr);
    const uint64_t arr_cls = fast_object_get_class(impl, arr);
    const size_t elem_size = static_cast<size_t>(std::max<int32_t>(
        1, cached_array_element_size(impl, arr_cls)));
    const uint64_t base = arr + impl->cached_arr_hdr_size;

    for (size_t i = 0; i < element_count; ++i) {
        const auto& v = elements[i];
        const uint64_t dst = base + i * elem_size;
        if (elem_kind == PROSCENIA_FIELD_STRING) {
            const uint64_t s =
                (v.kind == PROSCENIA_VAL_UTF8_VIEW && v.as.utf8.data)
                    ? guest_string_new(impl, std::string_view(v.as.utf8.data, v.as.utf8.length))
                    : guest_string_new(impl, "");
            guest_write_ref_slot(impl, arr, dst, s);
        } else if (elem_kind == PROSCENIA_FIELD_UNITY_OBJECT ||
                   elem_kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS) {
            const uint64_t p = (v.kind == PROSCENIA_VAL_OBJECT) ? v.as.obj : 0u;
            guest_write_ref_slot(impl, arr, dst, p);
        } else if (elem_kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
            if (v.kind == PROSCENIA_VAL_OBJECT && v.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                const uint64_t unboxed = gcall1(impl, impl->exp.object_unbox, v.as.obj);
                std::vector<uint8_t> tmp(elem_size, 0u);
                if (guest_read(impl, unboxed, tmp.data(), elem_size)) {
                    (void)guest_write(impl, dst, tmp.data(), elem_size);
                }
            }
        } else {
            const uint64_t raw = v.as.u64;
            (void)guest_write(impl, dst, &raw, std::min(elem_size, sizeof(raw)));
        }
    }

    auto write_ref_field_fast = [&](uint64_t target, uint64_t field, uint64_t val) {
        if (impl->fast_direct_ref_write_verified) {
            const auto fi = cached_field_info(impl, field);
            if (!fi.is_static && fi.offset >= impl->cached_obj_hdr_size && fi.byte_size == 8u &&
                guest_write_pod(impl, target + fi.offset, val)) {
                return;
            }
        }
        (void)gcall3(impl, impl->exp.field_set_value_object, target, field, val);
    };

    if (container_kind == PROSCENIA_FIELD_ARRAY) {
        write_ref_field_fast(obj, f, arr);
        return PROSCENIA_SCRIPT_OK;
    }

    const uint64_t list_cls =
        gcall1(impl, impl->exp.class_from_il2cpp_type, gcall1(impl, impl->exp.field_get_type, f));
    if (list_cls == 0u) return PROSCENIA_SCRIPT_ERR_INTERNAL;
    const uint64_t list_obj = gcall1(impl, impl->exp.object_new, list_cls);
    if (list_obj == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    ScopedWireGcPin list_pin(impl, list_obj);
    pin_recent_guest_object(impl, list_obj);

    if (const uint64_t fi = find_field_recursive(impl, list_cls, "_items")) {
        write_ref_field_fast(list_obj, fi, arr);
    }
    if (const uint64_t fs = find_field_recursive(impl, list_cls, "_size")) {
        const auto sfi = cached_field_info(impl, fs);
        const int32_t sz = static_cast<int32_t>(element_count);
        if (!sfi.is_static && sfi.offset >= impl->cached_obj_hdr_size && sfi.byte_size == 4u) {
            (void)guest_write_pod(impl, list_obj + sfi.offset, sz);
        } else {
            GuestAlloc g_sz(impl, 4u);
            if (g_sz) {
                (void)guest_write_pod(impl, g_sz.addr, sz);
                (void)gcall3(impl, impl->exp.field_set_value, list_obj, fs, g_sz.addr);
            }
        }
    }
    if (const uint64_t fv = find_field_recursive(impl, list_cls, "_version")) {
        const auto vfi = cached_field_info(impl, fv);
        const int32_t ver = 0;
        if (!vfi.is_static && vfi.offset >= impl->cached_obj_hdr_size && vfi.byte_size == 4u) {
            (void)guest_write_pod(impl, list_obj + vfi.offset, ver);
        } else {
            GuestAlloc g_ver(impl, 4u);
            if (g_ver) {
                (void)guest_write_pod(impl, g_ver.addr, ver);
                (void)gcall3(impl, impl->exp.field_set_value, list_obj, fv, g_ver.addr);
            }
        }
    }
    write_ref_field_fast(obj, f, list_obj);
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_create_object_array(proscenia_script_host_t* host,
                                                   proscenia_vm_class_t elem_class_h,
                                                   const proscenia_vm_object_t* items, size_t count,
                                                   proscenia_vm_object_t* out_array,
                                                   proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp-wire create_object_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t ek = (elem_class_h != PROSCENIA_VM_HANDLE_NULL) ? elem_class_h : impl->cls_object;
    if (ek == 0u) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    const uint64_t arr = gcall2(impl, impl->exp.array_new, ek, count);
    if (arr == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    pin_recent_guest_object(impl, arr);
    if (items && count > 0u) {
        const uint64_t base = arr + impl->cached_arr_hdr_size;
        for (size_t i = 0; i < count; ++i) {
            guest_write_ref_slot(impl, arr, base + i * 8u, items[i]);
        }
    }
    *out_array = arr;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_create_object_array_from_type(
    proscenia_script_host_t* host, proscenia_vm_object_t system_type_obj,
    const proscenia_vm_object_t* items, size_t count, proscenia_vm_object_t* out_array,
    proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp-wire create_object_array_from_type");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    uint64_t ek = impl->cls_object;
    if (system_type_obj != PROSCENIA_VM_HANDLE_NULL) {
        if (const uint64_t c = cached_class_from_system_type(impl, system_type_obj)) {
            ek = c;
        }
    }
    return il2w_create_object_array(host, ek, items, count, out_array, out_err);
}

proscenia_script_status_t il2w_get_field_bytes(proscenia_script_host_t* host,
                                               proscenia_vm_object_t obj,
                                               const char* field_name_utf8, void* out_buf,
                                               size_t buf_size, size_t* out_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || !field_name_utf8 ||
        !out_buf) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t klass = fast_object_get_class(impl, obj);
    const uint64_t f = find_field_recursive(impl, klass, field_name_utf8);
    if (f == 0u) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;

    const auto fi = cached_field_info(impl, f);
    if (buf_size < fi.byte_size) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (!guest_read(impl, obj + fi.offset, out_buf, fi.byte_size)) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    if (out_size) *out_size = fi.byte_size;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_get_array_data(proscenia_script_host_t* host,
                                              proscenia_vm_object_t array_obj,
                                              const void** out_data, size_t* out_length,
                                              size_t* out_elem_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || array_obj == PROSCENIA_VM_HANDLE_NULL || !out_data ||
        !out_length || !out_elem_size) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const size_t len = fast_array_length(impl, array_obj);
    const uint64_t arr_cls = fast_object_get_class(impl, array_obj);
    const size_t esz = static_cast<size_t>(
        std::max<int32_t>(0, cached_array_element_size(impl, arr_cls)));
    const size_t total = len * esz;

    std::lock_guard<std::recursive_mutex> lock(impl->mu);
    flush_dirty_array_cache(impl);
    impl->array_read_cache.resize(total);
    const uint64_t g_data_addr = array_obj + impl->cached_arr_hdr_size;
    if (total > 0u && !guest_read(impl, g_data_addr, impl->array_read_cache.data(), total)) {
        impl->array_read_guest_data_addr = 0u;
        impl->array_read_orig.clear();
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    impl->array_read_orig = impl->array_read_cache;
    impl->array_read_guest_data_addr = (total > 0u) ? g_data_addr : 0u;
    *out_length = len;
    *out_elem_size = esz;
    *out_data = impl->array_read_cache.data();
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_create_string(proscenia_script_host_t* host,
                                             proscenia_utf8_view_t utf8,
                                             proscenia_vm_object_t* out_string,
                                             proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_string) {
        set_err(out_err, "invalid arguments to il2cpp-wire create_string");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t s = guest_string_new(
        impl, utf8.data ? std::string_view(utf8.data, utf8.length) : std::string_view{});
    if (s == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    *out_string = s;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_create_float_array(proscenia_script_host_t* host, size_t length,
                                                  proscenia_vm_object_t* out_array,
                                                  proscenia_error_buf_t* out_err) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || impl->cls_single == 0u || !out_array) {
        set_err(out_err, "invalid arguments to il2cpp-wire create_float_array");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const uint64_t arr = gcall2(impl, impl->exp.array_new, impl->cls_single, length);
    if (arr == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    pin_recent_guest_object(impl, arr);
    *out_array = arr;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_write_array_data(proscenia_script_host_t* host,
                                                proscenia_vm_object_t array_obj,
                                                size_t element_offset, const void* src_data,
                                                size_t byte_length) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || array_obj == PROSCENIA_VM_HANDLE_NULL || !src_data) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    const size_t len = fast_array_length(impl, array_obj);
    const uint64_t arr_cls = fast_object_get_class(impl, array_obj);
    const size_t esz = static_cast<size_t>(
        std::max<int32_t>(0, cached_array_element_size(impl, arr_cls)));
    if (element_offset > len || byte_length > (len - element_offset) * esz) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    if (!guest_write(impl, array_obj + impl->cached_arr_hdr_size + element_offset * esz, src_data,
                     byte_length)) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_get_field_data(proscenia_script_host_t* host,
                                              proscenia_vm_object_t obj, uint32_t field_id,
                                              proscenia_field_kind_t kind, void* out_buf,
                                              size_t buf_size, size_t* out_size) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || obj == PROSCENIA_VM_HANDLE_NULL || field_id == 0u ||
        !out_buf) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    uint64_t f = 0u;
    {
        std::lock_guard<std::recursive_mutex> lock(impl->mu);
        if (field_id > impl->field_defs.size()) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        f = impl->field_defs[field_id - 1u];
    }
    if (f == 0u) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;

    const auto fi = cached_field_info(impl, f);
    if (kind == PROSCENIA_FIELD_STRING || kind == PROSCENIA_FIELD_UNITY_OBJECT ||
        kind == PROSCENIA_FIELD_SERIALIZABLE_CLASS || kind == PROSCENIA_FIELD_ARRAY ||
        kind == PROSCENIA_FIELD_LIST) {
        if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
        uint64_t val = 0u;
        if (!guest_read(impl, obj + fi.offset, &val, sizeof(val))) {
            return PROSCENIA_SCRIPT_ERR_INTERNAL;
        }
        std::memcpy(out_buf, &val, sizeof(val));
        if (out_size) *out_size = sizeof(val);
        return PROSCENIA_SCRIPT_OK;
    }
    if (kind == PROSCENIA_FIELD_SERIALIZABLE_VALUE) {
        if (buf_size < sizeof(proscenia_vm_object_t)) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
        const uint64_t ft = gcall1(impl, impl->exp.field_get_type, f);
        const uint64_t vk = ft ? gcall1(impl, impl->exp.class_from_il2cpp_type, ft) : 0u;
        if (vk == 0u) return PROSCENIA_SCRIPT_ERR_INTERNAL;
        const uint64_t boxed = gcall2(impl, impl->exp.value_box, vk, obj + fi.offset);
        std::memcpy(out_buf, &boxed, sizeof(boxed));
        if (out_size) *out_size = sizeof(boxed);
        return PROSCENIA_SCRIPT_OK;
    }
    size_t sz = fi.byte_size;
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
        default: break;
    }
    if (buf_size < sz) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (!guest_read(impl, obj + fi.offset, out_buf, sz)) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    if (out_size) *out_size = sz;
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_read_string_utf8(proscenia_script_host_t* host,
                                                proscenia_vm_object_t string_obj, char* out_buf,
                                                size_t buf_size, size_t* out_len) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || !out_len) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    if (string_obj == PROSCENIA_VM_HANDLE_NULL) {
        *out_len = 0u;
        return PROSCENIA_SCRIPT_OK;
    }
    const std::string utf8 = guest_il2cpp_string_to_utf8(impl, string_obj);
    *out_len = utf8.size();
    if (out_buf && buf_size > 0u && !utf8.empty()) {
        std::memcpy(out_buf, utf8.data(), std::min(buf_size, utf8.size()));
    }
    return PROSCENIA_SCRIPT_OK;
}

proscenia_script_status_t il2w_box_value_bytes(proscenia_script_host_t* host,
                                               proscenia_vm_class_t value_class,
                                               const void* data_ptr, size_t data_size,
                                               proscenia_vm_object_t* out_object) {
    auto* impl = get_impl(host);
    if (!impl || !impl->initialized || value_class == PROSCENIA_VM_HANDLE_NULL || !data_ptr ||
        data_size == 0u || !out_object) {
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    GuestAlloc g_val(impl, data_size);
    if (!g_val) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    if (!guest_write(impl, g_val.addr, data_ptr, data_size)) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }
    const uint64_t boxed = gcall2(impl, impl->exp.value_box, value_class, g_val.addr);
    if (boxed == 0u) return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    *out_object = boxed;
    return PROSCENIA_SCRIPT_OK;
}

const uint32_t kIl2CppWireCaps = PROSCENIA_SCRIPT_CAP_WIN64_IL2CPP | PROSCENIA_SCRIPT_CAP_NO_JIT |
                                 PROSCENIA_SCRIPT_CAP_REFLECTION | PROSCENIA_SCRIPT_CAP_PINVOKE |
                                 PROSCENIA_SCRIPT_CAP_GC_HANDLES;

const proscenia_script_host_vtable_t kIl2CppWireVtable = {
    static_cast<uint32_t>(sizeof(proscenia_script_host_vtable_t)),
    PROSCENIA_SCRIPT_ABI_VERSION,
    "il2cpp-wire-win64",
    kIl2CppWireCaps,
    il2w_destroy,
    il2w_init,
    il2w_shutdown,
    il2w_register_icall,
    il2w_invoke_icall,
    il2w_load_assembly_bytes,
    il2w_load_assembly_file,
    il2w_find_class,
    il2w_find_method,
    il2w_create_object,
    il2w_retain_handle,
    il2w_release_handle,
    il2w_resolve_handle,
    il2w_invoke_method,
    il2w_collect_garbage,
    il2w_get_stats,
    il2w_attach_thread,
    il2w_detach_thread,
    il2w_set_field_ptr,
    il2w_get_field_ptr,
    il2w_create_byte_array,
    il2w_create_object_from_type,
    il2w_set_field_object,
    il2w_create_string_array,
    il2w_get_gc_handle_intptr,
    il2w_is_instance_of_type,
    il2w_get_object_class,
    il2w_get_serializable_fields,
    il2w_set_field_data,
    il2w_set_field_list_or_array,
    il2w_create_object_array,
    il2w_create_object_array_from_type,
    il2w_get_field_bytes,
    il2w_get_array_data,
    il2w_create_string,
    il2w_create_float_array,
    il2w_write_array_data,
    il2w_get_field_data,
    il2w_read_string_utf8,
    il2w_box_value_bytes,
};

proscenia_script_status_t il2w_create_host(proscenia_script_host_t** out_host,
                                           proscenia_error_buf_t* out_err) {
    if (!out_host) {
        set_err(out_err, "out_host is null");
        return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
    }
    auto* impl = new (std::nothrow) Il2CppWireImpl();
    auto* host = new (std::nothrow) proscenia_script_host_t{&kIl2CppWireVtable, impl};
    if (!impl || !host) {
        delete impl;
        delete host;
        set_err(out_err, "out of memory creating il2cpp-wire host");
        return PROSCENIA_SCRIPT_ERR_OUT_OF_MEMORY;
    }
    *out_host = host;
    return PROSCENIA_SCRIPT_OK;
}

const proscenia_script_backend_descriptor_t kIl2CppWireDescriptor = {
    static_cast<uint32_t>(sizeof(proscenia_script_backend_descriptor_t)),
    PROSCENIA_SCRIPT_ABI_VERSION,
    "il2cpp-wire-win64",
    kIl2CppWireCaps,
    il2w_create_host,
};

} // namespace

extern "C" const proscenia_script_backend_descriptor_t*
proscenia_il2cpp_wire_backend_descriptor(void) {
    return &kIl2CppWireDescriptor;
}

extern "C" void proscenia_il2cpp_wire_set_library_path(const char* wire_dllhost_lib_utf8) {
    std::lock_guard<std::mutex> lock(g_lib_override_mu);
    if (wire_dllhost_lib_utf8 && wire_dllhost_lib_utf8[0] != '\0') {
        g_lib_path_override = wire_dllhost_lib_utf8;
    } else {
        g_lib_path_override.clear();
    }
}
