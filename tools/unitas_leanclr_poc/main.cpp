#include "leanclr_backend.h"
#include "unitas/engine/runtime.hpp"

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: unitas_leanclr_poc <managed_dir> <bcl_dir>\n");
        return 2;
    }

    unitas_script_host_t* host = nullptr;
    char err_buf[512] = {};
    unitas_error_buf_t err{err_buf, sizeof(err_buf)};
    const auto* desc = unitas_leanclr_backend_descriptor();
    std::printf("backend=%s abi=%u caps=0x%x\n", desc->backend_name, desc->abi_version,
                desc->capabilities);

    if (desc->create_host(&host, &err) != UNITAS_SCRIPT_OK) {
        std::fprintf(stderr, "create_host failed: %s\n", err_buf);
        return 1;
    }

    unitas::Runtime runtime(host);
    unitas::RuntimeConfig cfg{};
    cfg.forbid_jit = true;
    cfg.managed_dir = argv[1];
    cfg.bcl_dir = argv[2];

    if (auto r = runtime.initialize(cfg); !r) {
        std::fprintf(stderr, "runtime init failed: %s\n", r.error().message.c_str());
        host->vtable->destroy(host);
        return 1;
    }
    std::printf("LeanCLR initialized cleanly with forbid_jit=1!\n");

    const std::vector<std::string> targets{
        "mscorlib",
        "Newtonsoft.Json",
        "Assembly-CSharp",
        "Elringus.Naninovel.Runtime",
        "Live2D.Cubism",
        "DOTween",
    };

    for (const auto& name : targets) {
        err_buf[0] = '\0';
        unitas_vm_assembly_t asm_h = 0;
        const auto st =
            host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &asm_h, &err);
        if (st == UNITAS_SCRIPT_OK) {
            std::printf("  [OK] loaded %s (handle=%llu)\n", name.c_str(),
                        static_cast<unsigned long long>(asm_h));
            runtime.register_loaded_assembly(name, asm_h);
        } else {
            std::printf("  [ERR] %s: %s\n", name.c_str(), err_buf);
        }
    }

    // Verify class & method lookup on real game assemblies.
    unitas_vm_assembly_t asm_nani = 0;
    if (host->vtable->load_assembly_bytes(host, "Elringus.Naninovel.Runtime", nullptr, 0,
                                          &asm_nani, &err) == UNITAS_SCRIPT_OK) {
        unitas_vm_class_t cls = 0;
        if (host->vtable->find_class(host, asm_nani, "Naninovel", "RuntimeInitializer", &cls) ==
            UNITAS_SCRIPT_OK) {
            unitas_vm_method_t m = 0;
            const auto ms =
                host->vtable->find_method(host, cls, "OnApplicationLoaded", 0u, &m);
            std::printf("  [PROBE] Naninovel.RuntimeInitializer::OnApplicationLoaded -> status=%d\n",
                        static_cast<int>(ms));
        } else {
            std::printf("  [PROBE] Naninovel.RuntimeInitializer class not found\n");
        }
    }

    // Test GC stepping.
    if (host->vtable->collect_garbage(host, 1) == UNITAS_SCRIPT_OK) {
        std::printf("  [OK] incremental GC cycle completed\n");
    }

    runtime.shutdown();
    host->vtable->destroy(host);
    return 0;
}
