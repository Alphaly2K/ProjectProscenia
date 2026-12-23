#include "wire_dllhost_provider.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

struct LeanclrMethodInfo {};
struct LeanclrException {};
struct LeanclrStackObject {
    const uint8_t* data = nullptr;
    size_t len = 0;
    uint8_t ret_buf[16] = {};
    size_t ret_len = 0;
};

namespace {

using ThunkFn = void (*)(void*, const LeanclrMethodInfo*, const LeanclrStackObject*,
                         LeanclrStackObject*, LeanclrException**);
std::unordered_map<std::string, ThunkFn> g_thunks;

template <typename T>
void append_arg(std::vector<uint8_t>& buf, const T& val) {
    const auto* p = reinterpret_cast<const uint8_t*>(&val);
    buf.insert(buf.end(), p, p + sizeof(T));
}

} // namespace

extern "C" void leanclr_get_argument(const LeanclrStackObject* args, size_t* off, void* dst,
                                     size_t n) {
    if (!args || !off || !dst || *off + n > args->len) return;
    std::memcpy(dst, args->data + *off, n);
    *off += n;
}

extern "C" void leanclr_set_return_value(LeanclrStackObject* ret, const void* src, size_t n) {
    if (!ret || !src || n > sizeof(ret->ret_buf)) return;
    std::memcpy(ret->ret_buf, src, n);
    ret->ret_len = n;
}

extern "C" void leanclr_register_pinvoke_func(const char* key, void*, ThunkFn fn) {
    if (key) g_thunks[key] = fn;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <libwire_dllhost.{dylib,so}> <test_dll>\n", argv[0]);
        return 2;
    }
#if defined(_WIN32)
    return 0;
#else
    const std::filesystem::path dll_path(argv[2]);
    const std::string dll_dir = dll_path.parent_path().string();
    const std::string dll_name = dll_path.filename().string();

    int failures = 0;
    auto check = [&](bool cond, const char* msg) {
        if (!cond) {
            std::fprintf(stderr, "FAIL: %s\n", msg);
            ++failures;
        }
    };

    check(proscenia::wire_dllhost_enable(argv[1], dll_dir.c_str()) == 0, "wire_dllhost_enable");

    // Eager signature validation rejects malformed descriptors immediately.
    check(proscenia::wire_dllhost_register_pinvoke("BadEmpty", dll_name.c_str(), "x", "") == -1,
          "empty sig rejected");
    check(proscenia::wire_dllhost_register_pinvoke("BadRet", dll_name.c_str(), "x", "z") == -1,
          "bad ret rejected");
    check(proscenia::wire_dllhost_register_pinvoke("BadBuf1", dll_name.c_str(), "x", "i<") == -1,
          "truncated buf rejected");
    check(proscenia::wire_dllhost_register_pinvoke("BadBuf2", dll_name.c_str(), "x", "i<f") == -1,
          "bad buf len kind rejected");
    check(proscenia::wire_dllhost_register_pinvoke("BadStrRet", dll_name.c_str(), "x", "si") == -1,
          "lowercase s ret rejected");

    // Repeated registration of the same key must reuse its slot (not hit 64-slot limit).
    for (int i = 0; i < 80; ++i) {
        check(proscenia::wire_dllhost_register_pinvoke("Test::MixF32", dll_name.c_str(),
                                                       "probe_mix_f32", "ffff") == 0,
              "MixF32 rebind");
    }
    check(proscenia::wire_dllhost_register_pinvoke("Test::MixedF64", dll_name.c_str(),
                                                   "probe_mixed_f64", "didid") == 0,
          "MixedF64 bind");
    check(proscenia::wire_dllhost_register_pinvoke("Test::InplaceAdd", dll_name.c_str(),
                                                   "probe_inplace_add", "v=ii") == 0,
          "InplaceAdd bind");

    // 1. Float32 positional XMM0..XMM2 -> XMM0
    {
        std::vector<uint8_t> abuf;
        append_arg(abuf, 2.0f);
        append_arg(abuf, 10.0f);
        append_arg(abuf, 0.25f);
        LeanclrStackObject args{abuf.data(), abuf.size()}, ret{};
        g_thunks["Test::MixF32"](nullptr, nullptr, &args, &ret, nullptr);
        float out = 0.0f;
        std::memcpy(&out, ret.ret_buf, sizeof(out));
        check(ret.ret_len == 4u && std::fabs(out - 4.0f) < 1e-5f, "MixF32 == 4.0");
    }

    // 2. Mixed integer/double slots -> XMM0 double
    {
        std::vector<uint8_t> abuf;
        append_arg<int32_t>(abuf, 3);
        append_arg(abuf, 2.5);
        append_arg<int32_t>(abuf, 4);
        append_arg(abuf, 1.25);
        LeanclrStackObject args{abuf.data(), abuf.size()}, ret{};
        g_thunks["Test::MixedF64"](nullptr, nullptr, &args, &ret, nullptr);
        double out = 0.0;
        std::memcpy(&out, ret.ret_buf, sizeof(out));
        check(ret.ret_len == 8u && std::fabs(out - 12.5) < 1e-9, "MixedF64 == 12.5");
    }

    // 3. In-place buffer copy-in / copy-out (=i)
    {
        uint8_t payload[4]{1u, 2u, 3u, 250u};
        void* ptr = payload;
        std::vector<uint8_t> abuf;
        append_arg(abuf, ptr);
        append_arg<int32_t>(abuf, 4);
        append_arg<int32_t>(abuf, 10);
        LeanclrStackObject args{abuf.data(), abuf.size()}, ret{};
        g_thunks["Test::InplaceAdd"](nullptr, nullptr, &args, &ret, nullptr);
        check(payload[0] == 11u && payload[1] == 12u && payload[2] == 13u && payload[3] == 4u,
              "InplaceAdd mutated buffer");
    }

    proscenia::wire_dllhost_shutdown();
    if (failures != 0) {
        std::fprintf(stderr, "wire_dllhost_provider test failed (%d errors)\n", failures);
        return 1;
    }
    std::printf("[OK] wire_dllhost_provider tests passed\n");
    return 0;
#endif
}
