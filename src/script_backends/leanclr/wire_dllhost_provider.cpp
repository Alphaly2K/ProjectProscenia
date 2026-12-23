#include "wire_dllhost_provider.hpp"

#include "wire_dllhost_c_abi.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

#if defined(LEANCLR_STATIC)
#include "public/leanclr.h"
#include "public/leanclr.hpp"
#endif

namespace proscenia {

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kDefaultInitBudget = 50000000ULL;
constexpr uint64_t kDefaultCallBudget = 50000000ULL;

struct LoadedDll {
    WireDllHost* host = nullptr;
    const proscenia_wire_dllhost_api_t* api = nullptr;
    ~LoadedDll() {
        if (host && api && api->destroy) api->destroy(host);
    }
};

struct BindingSpec {
    std::string dll_name;
    std::string export_name;
    std::string sig_desc;
};

struct WireHostState {
    std::mutex mu;
    void* dylib = nullptr;
    proscenia_wire_dllhost_api_t api{};
    std::string dll_dir;
    std::unordered_map<std::string, std::unique_ptr<LoadedDll>> loaded;
    std::vector<std::unique_ptr<BindingSpec>> bindings;
};

WireHostState& state() {
    static WireHostState s;
    return s;
}

std::string resolve_dll_path(const std::string& dll_dir, const std::string& dll_name) {
    const fs::path p(dll_name);
    if (p.is_absolute()) return p.string();
    fs::path cand = fs::path(dll_dir) / p;
    std::error_code ec;
    if (fs::exists(cand, ec)) return cand.string();
    if (p.extension().empty()) {
        fs::path with_ext = fs::path(dll_dir) / (dll_name + ".dll");
        if (fs::exists(with_ext, ec)) return with_ext.string();
    }
    return cand.string();
}

LoadedDll* get_or_load_dll_locked(WireHostState& st, const std::string& dll_name) {
    if (!st.dylib || !st.api.load) return nullptr;
    if (auto it = st.loaded.find(dll_name); it != st.loaded.end()) {
        return it->second.get();
    }
    const std::string path = resolve_dll_path(st.dll_dir, dll_name);
    char err[512] = {};
    WireDllHost* raw = st.api.load(path.c_str(), kDefaultInitBudget, err, sizeof(err));
    if (!raw) {
        std::fprintf(stderr, "[wire-dllhost] load '%s' failed: %s\n", path.c_str(), err);
        return nullptr;
    }
    auto entry = std::make_unique<LoadedDll>();
    entry->host = raw;
    entry->api = &st.api;
    LoadedDll* ptr = entry.get();
    st.loaded.emplace(dll_name, std::move(entry));
    return ptr;
}

#if defined(LEANCLR_STATIC)
struct TempBuf {
    uint64_t guest_addr = 0;
    void* host_ptr = nullptr;
    size_t len = 0;
    bool copy_out = false;
};

constexpr size_t kMaxWireBindings = 64u;
BindingSpec* g_binding_slots[kMaxWireBindings] = {};

void invoke_binding_slot(size_t slot, const LeanclrStackObject* args, LeanclrStackObject* ret) {
    if (slot >= kMaxWireBindings || !g_binding_slots[slot]) return;
    const BindingSpec& spec = *g_binding_slots[slot];
    if (spec.sig_desc.empty()) return;

    auto& st = state();
    std::lock_guard<std::mutex> lock(st.mu);
    LoadedDll* dll = get_or_load_dll_locked(st, spec.dll_name);
    if (!dll || !dll->api->find_export || !dll->api->call_ex) return;
    const uint64_t target = dll->api->find_export(dll->host, spec.export_name.c_str());
    if (target == 0u) {
        std::fprintf(stderr, "[wire-dllhost] export '%s' not found in '%s'\n",
                     spec.export_name.c_str(), spec.dll_name.c_str());
        return;
    }

    const char ret_kind = spec.sig_desc[0];
    const std::string_view arg_sig(spec.sig_desc.data() + 1u, spec.sig_desc.size() - 1u);
    size_t off = 0;
    std::vector<uint64_t> raw_args;
    std::vector<TempBuf> temps;
    uint64_t fp_args[4] = {};
    uint8_t fp_mask = 0u;
    bool ok = true;

    for (size_t i = 0; i < arg_sig.size() && ok; ++i) {
        const char k = arg_sig[i];
        const size_t pos = raw_args.size();
        if (k == 'i') {
            int32_t v = 0;
            if (args) leanclr_get_argument(args, &off, &v, sizeof(v));
            raw_args.push_back(static_cast<uint64_t>(static_cast<uint32_t>(v)));
        } else if (k == 'q') {
            uint64_t v = 0;
            if (args) leanclr_get_argument(args, &off, &v, sizeof(v));
            raw_args.push_back(v);
        } else if (k == 'f') {
            float fv = 0.0f;
            if (args) leanclr_get_argument(args, &off, &fv, sizeof(fv));
            uint32_t bits = 0;
            std::memcpy(&bits, &fv, sizeof(bits));
            if (pos < 4u) {
                fp_args[pos] = static_cast<uint64_t>(bits);
                fp_mask = static_cast<uint8_t>(fp_mask | (1u << pos));
            }
            raw_args.push_back(static_cast<uint64_t>(bits));
        } else if (k == 'd') {
            double dv = 0.0;
            if (args) leanclr_get_argument(args, &off, &dv, sizeof(dv));
            uint64_t bits = 0;
            std::memcpy(&bits, &dv, sizeof(bits));
            if (pos < 4u) {
                fp_args[pos] = bits;
                fp_mask = static_cast<uint8_t>(fp_mask | (1u << pos));
            }
            raw_args.push_back(bits);
        } else if (k == '<' || k == '>' || k == '=') {
            if (i + 1u >= arg_sig.size() || (arg_sig[i + 1u] != 'i' && arg_sig[i + 1u] != 'q')) {
                ok = false;
                break;
            }
            void* host_ptr = nullptr;
            uint64_t len = 0;
            if (args) leanclr_get_argument(args, &off, &host_ptr, sizeof(host_ptr));
            const char lk = arg_sig[++i];
            if (lk == 'i') {
                int32_t l32 = 0;
                if (args) leanclr_get_argument(args, &off, &l32, sizeof(l32));
                len = l32 > 0 ? static_cast<uint64_t>(l32) : 0u;
            } else {
                if (args) leanclr_get_argument(args, &off, &len, sizeof(len));
            }
            uint64_t guest_addr = 0;
            if (host_ptr && len > 0u) {
                guest_addr = dll->api->alloc(dll->host, len);
                if (guest_addr == 0u) {
                    ok = false;
                    break;
                }
                if ((k == '<' || k == '=') &&
                    dll->api->write_mem(dll->host, guest_addr,
                                        static_cast<const uint8_t*>(host_ptr),
                                        static_cast<size_t>(len)) != 0) {
                    dll->api->free_mem(dll->host, guest_addr);
                    ok = false;
                    break;
                }
                temps.push_back(TempBuf{guest_addr, host_ptr, static_cast<size_t>(len),
                                        k == '>' || k == '='});
            }
            raw_args.push_back(guest_addr);
            raw_args.push_back(len);
        } else {
            ok = false;
        }
    }

    uint64_t ret_int = 0;
    uint64_t ret_xmm0 = 0;
    char err[512] = {};
    if (ok) {
        const int32_t rc = dll->api->call_ex(
            dll->host, target, raw_args.data(), raw_args.size(), fp_args, fp_mask,
            kDefaultCallBudget, &ret_int, &ret_xmm0, err, sizeof(err));
        if (rc != 0) {
            std::fprintf(stderr, "[wire-dllhost] call '%s::%s' failed (%d): %s\n",
                         spec.dll_name.c_str(), spec.export_name.c_str(), rc, err);
            ok = false;
        }
    }

    for (const auto& tb : temps) {
        if (ok && tb.copy_out && tb.host_ptr && tb.len > 0u) {
            (void)dll->api->read_mem(dll->host, tb.guest_addr,
                                     static_cast<uint8_t*>(tb.host_ptr), tb.len);
        }
        if (tb.guest_addr != 0u) {
            (void)dll->api->free_mem(dll->host, tb.guest_addr);
        }
    }

    if (ret && ok) {
        if (ret_kind == 'i') {
            const uint32_t v = static_cast<uint32_t>(ret_int);
            leanclr_set_return_value(ret, &v, sizeof(v));
        } else if (ret_kind == 'q') {
            leanclr_set_return_value(ret, &ret_int, sizeof(ret_int));
        } else if (ret_kind == 'f') {
            const uint32_t bits = static_cast<uint32_t>(ret_xmm0);
            float fv = 0.0f;
            std::memcpy(&fv, &bits, sizeof(fv));
            leanclr_set_return_value(ret, &fv, sizeof(fv));
        } else if (ret_kind == 'd') {
            double dv = 0.0;
            std::memcpy(&dv, &ret_xmm0, sizeof(dv));
            leanclr_set_return_value(ret, &dv, sizeof(dv));
        }
    }
}

template <size_t Slot>
void thunk_slot(LeanclrMethodPointer, const LeanclrMethodInfo*, const LeanclrStackObject* args,
                LeanclrStackObject* ret, LeanclrException**) {
    invoke_binding_slot(Slot, args, ret);
}

using ThunkFn = void (*)(LeanclrMethodPointer, const LeanclrMethodInfo*,
                         const LeanclrStackObject*, LeanclrStackObject*, LeanclrException**);

template <size_t... Is>
const ThunkFn* make_thunk_table(std::index_sequence<Is...>) {
    static const ThunkFn kTable[sizeof...(Is)] = {&thunk_slot<Is>...};
    return kTable;
}

ThunkFn get_thunk(size_t slot) {
    static const ThunkFn* kTable = make_thunk_table(std::make_index_sequence<kMaxWireBindings>{});
    return slot < kMaxWireBindings ? kTable[slot] : nullptr;
}
#endif

} // namespace

int wire_dllhost_enable(const char* dylib_path, const char* dll_dir) {
#if defined(_WIN32)
    (void)dylib_path;
    (void)dll_dir;
    return -1;
#else
    if (!dylib_path || dylib_path[0] == '\0' || !dll_dir || dll_dir[0] == '\0') {
        return -1;
    }
    auto& st = state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.loaded.clear();
    if (st.dylib) {
        ::dlclose(st.dylib);
        st.dylib = nullptr;
        std::memset(&st.api, 0, sizeof(st.api));
    }
    void* lib = ::dlopen(dylib_path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::fprintf(stderr, "[wire-dllhost] dlopen('%s') failed: %s\n", dylib_path, ::dlerror());
        return -2;
    }
    auto sym = [&](auto& dst, const char* name) {
        using Fn = std::remove_reference_t<decltype(dst)>;
        dst = reinterpret_cast<Fn>(::dlsym(lib, name));
        return dst != nullptr;
    };
    proscenia_wire_dllhost_api_t api{};
    const bool ok = sym(api.abi_version, "wire_dllhost_abi_version") &&
                    sym(api.load, "wire_dllhost_load") &&
                    sym(api.destroy, "wire_dllhost_destroy") &&
                    sym(api.find_export, "wire_dllhost_find_export") &&
                    sym(api.alloc, "wire_dllhost_alloc") &&
                    sym(api.free_mem, "wire_dllhost_free") &&
                    sym(api.write_mem, "wire_dllhost_write") &&
                    sym(api.read_mem, "wire_dllhost_read") &&
                    sym(api.call_ex, "wire_dllhost_call_ex") &&
                    sym(api.retired_instructions, "wire_dllhost_retired_instructions");
    if (!ok || api.abi_version() != PROSCENIA_WIRE_DLLHOST_ABI_VERSION) {
        ::dlclose(lib);
        return -3;
    }
    st.dylib = lib;
    st.api = api;
    st.dll_dir = dll_dir;
    return 0;
#endif
}

void wire_dllhost_shutdown() {
#if !defined(_WIN32)
    auto& st = state();
    std::lock_guard<std::mutex> lock(st.mu);
    st.loaded.clear();
    if (st.dylib) {
        ::dlclose(st.dylib);
        st.dylib = nullptr;
        std::memset(&st.api, 0, sizeof(st.api));
    }
    st.dll_dir.clear();
#endif
}

int wire_dllhost_register_pinvoke(const char* pinvoke_key, const char* dll_name,
                                  const char* export_name, const char* sig_desc) {
#if defined(LEANCLR_STATIC)
    if (!pinvoke_key || !dll_name || !export_name || !sig_desc || sig_desc[0] == '\0') {
        return -1;
    }
    auto& st = state();
    std::lock_guard<std::mutex> lock(st.mu);
    const size_t slot = st.bindings.size();
    if (slot >= kMaxWireBindings) return -2;
    auto spec = std::make_unique<BindingSpec>();
    spec->dll_name = dll_name;
    spec->export_name = export_name;
    spec->sig_desc = sig_desc;
    g_binding_slots[slot] = spec.get();
    st.bindings.push_back(std::move(spec));
    leanclr_register_pinvoke_func(pinvoke_key, nullptr, get_thunk(slot));
    return 0;
#else
    (void)pinvoke_key;
    (void)dll_name;
    (void)export_name;
    (void)sig_desc;
    return -1;
#endif
}

} // namespace proscenia
