#include "wire_dllhost_c_abi.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace {

template <typename Fn>
bool load_sym(void* lib, const char* name, Fn& out) {
    void* raw = ::dlsym(lib, name);
    std::memcpy(&out, &raw, sizeof(out));
    return out != nullptr;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <libwire_dllhost.{dylib,so}> <test_dll>\n", argv[0]);
        return 2;
    }
#if defined(_WIN32)
    return 0;
#else
    void* lib = ::dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::fprintf(stderr, "dlopen failed: %s\n", ::dlerror());
        return 1;
    }
    proscenia_wire_dllhost_api_t api{};
    const bool syms_ok = load_sym(lib, "wire_dllhost_abi_version", api.abi_version) &&
                         load_sym(lib, "wire_dllhost_load", api.load) &&
                         load_sym(lib, "wire_dllhost_destroy", api.destroy) &&
                         load_sym(lib, "wire_dllhost_find_export", api.find_export) &&
                         load_sym(lib, "wire_dllhost_alloc", api.alloc) &&
                         load_sym(lib, "wire_dllhost_free", api.free_mem) &&
                         load_sym(lib, "wire_dllhost_write", api.write_mem) &&
                         load_sym(lib, "wire_dllhost_read", api.read_mem) &&
                         load_sym(lib, "wire_dllhost_call_ex", api.call_ex) &&
                         load_sym(lib, "wire_dllhost_retired_instructions",
                                  api.retired_instructions);
    if (!syms_ok || api.abi_version() != PROSCENIA_WIRE_DLLHOST_ABI_VERSION) {
        std::fprintf(stderr, "wire_dllhost ABI mismatch\n");
        ::dlclose(lib);
        return 1;
    }

    char err[512] = {};
    WireDllHost* host = api.load(argv[2], 5000000ULL, err, sizeof(err));
    if (!host) {
        std::fprintf(stderr, "load failed: %s\n", err);
        ::dlclose(lib);
        return 1;
    }

    int failures = 0;
    auto check_export = [&](const char* name) -> uint64_t {
        const uint64_t addr = api.find_export(host, name);
        if (addr == 0u) {
            std::fprintf(stderr, "missing export %s\n", name);
            ++failures;
        }
        return addr;
    };

    // 1. Float32 XMM0..XMM2 -> XMM0
    if (const uint64_t fn = check_export("probe_mix_f32")) {
        const float a = 2.0f, b = 10.0f, t = 0.25f;
        uint32_t ab = 0, bb = 0, tb = 0;
        std::memcpy(&ab, &a, 4);
        std::memcpy(&bb, &b, 4);
        std::memcpy(&tb, &t, 4);
        const uint64_t fp[4]{ab, bb, tb, 0u};
        uint64_t ri = 0, rx = 0;
        if (api.call_ex(host, fn, nullptr, 0u, fp, 0x07u, 1000000ULL, &ri, &rx, err, sizeof(err)) !=
            0) {
            std::fprintf(stderr, "probe_mix_f32 failed: %s\n", err);
            ++failures;
        } else {
            const uint32_t rb = static_cast<uint32_t>(rx);
            float rf = 0.0f;
            std::memcpy(&rf, &rb, 4);
            if (std::fabs(rf - 4.0f) > 1e-5f) {
                std::fprintf(stderr, "probe_mix_f32 got %.6f expected 4.0\n", rf);
                ++failures;
            }
        }
    }

    // 2. Mixed positional slots: RCX=3, XMM1=2.5, R8=4, XMM3=1.25 -> XMM0=12.5
    if (const uint64_t fn = check_export("probe_mixed_f64")) {
        const double x = 2.5, y = 1.25;
        uint64_t xb = 0, yb = 0;
        std::memcpy(&xb, &x, 8);
        std::memcpy(&yb, &y, 8);
        const uint64_t ia[4]{3u, 0u, 4u, 0u};
        const uint64_t fp[4]{0u, xb, 0u, yb};
        uint64_t ri = 0, rx = 0;
        if (api.call_ex(host, fn, ia, 4u, fp, 0x0Au, 1000000ULL, &ri, &rx, err, sizeof(err)) != 0) {
            std::fprintf(stderr, "probe_mixed_f64 failed: %s\n", err);
            ++failures;
        } else {
            double rd = 0.0;
            std::memcpy(&rd, &rx, 8);
            if (std::fabs(rd - 12.5) > 1e-9) {
                std::fprintf(stderr, "probe_mixed_f64 got %.6f expected 12.5\n", rd);
                ++failures;
            }
        }
    }

    // 3. Copy-in / copy-out buffer marshaling (probe_xor_buf) + in-place mutate (probe_inplace_add)
    if (const uint64_t fn = check_export("probe_xor_buf")) {
        const std::string msg = "Proscenia+Wire InOut Test!";
        const uint64_t g_in = api.alloc(host, msg.size());
        const uint64_t g_out = api.alloc(host, msg.size());
        if (!g_in || !g_out) {
            std::fprintf(stderr, "alloc failed\n");
            ++failures;
        } else {
            api.write_mem(host, g_in, reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
            const uint64_t args[4]{g_in, msg.size(), g_out, 0x5Au};
            uint64_t ri = 0, rx = 0;
            if (api.call_ex(host, fn, args, 4u, nullptr, 0u, 1000000ULL, &ri, &rx, err,
                            sizeof(err)) != 0) {
                std::fprintf(stderr, "probe_xor_buf failed: %s\n", err);
                ++failures;
            } else {
                std::vector<uint8_t> out(msg.size());
                api.read_mem(host, g_out, out.data(), out.size());
                uint32_t exp_sum = 0;
                for (size_t i = 0; i < msg.size(); ++i) {
                    const uint8_t ev = static_cast<uint8_t>(static_cast<uint8_t>(msg[i]) ^ 0x5Au ^
                                                            static_cast<uint8_t>(i & 0xFFu));
                    if (out[i] != ev) ++failures;
                    exp_sum = exp_sum * 33u + ev;
                }
                if (static_cast<uint32_t>(ri) != exp_sum) ++failures;
            }
            api.free_mem(host, g_in);
            api.free_mem(host, g_out);
        }
    }

    if (const uint64_t fn = check_export("probe_inplace_add")) {
        std::vector<uint8_t> buf{1u, 2u, 3u, 250u};
        const uint64_t g_buf = api.alloc(host, buf.size());
        api.write_mem(host, g_buf, buf.data(), buf.size());
        const uint64_t args[3]{g_buf, buf.size(), 10u};
        uint64_t ri = 0, rx = 0;
        if (api.call_ex(host, fn, args, 3u, nullptr, 0u, 1000000ULL, &ri, &rx, err, sizeof(err)) !=
            0) {
            std::fprintf(stderr, "probe_inplace_add failed: %s\n", err);
            ++failures;
        } else {
            api.read_mem(host, g_buf, buf.data(), buf.size());
            if (buf[0] != 11u || buf[1] != 12u || buf[2] != 13u || buf[3] != 4u) ++failures;
        }
        api.free_mem(host, g_buf);
    }

    api.destroy(host);
    ::dlclose(lib);
    if (failures != 0) {
        std::fprintf(stderr, "wire_dllhost test failed (%d errors)\n", failures);
        return 1;
    }
    std::printf("[OK] wire_dllhost_c_abi tests passed\n");
    return 0;
#endif
}
