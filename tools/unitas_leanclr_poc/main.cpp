#include "leanclr_backend.h"
#include "unitas/assets/asset_database.hpp"
#include "unitas/engine/runtime.hpp"
#include "unitas/engine/unity_object_bridge.hpp"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: unitas_leanclr_poc <managed_dir> <bcl_dir>\n");
        return 2;
    }

    unitas_script_host_t* host = nullptr;
    char err_buf[2048] = {};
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

    // Initialize AssetDatabase and wire UnityObjectBridge BEFORE resolving game methods.
    const std::string data_dir =
        (argc >= 4) ? std::string(argv[3])
                    : std::filesystem::path(argv[1]).parent_path().string();
    unitas::AssetDatabase assets(data_dir);
    if (auto gi = assets.load_global_indices(); gi) {
        std::printf("  [ASSETS] loaded ResourceManager entries=%zu from %s\n",
                    assets.resource_entry_count(), data_dir.c_str());
    } else {
        std::printf("  [ASSETS] load_global_indices skipped: %s\n", gi.error().message.c_str());
    }

    unitas_vm_assembly_t asm_core = 0;
    if (host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr, 0, &asm_core,
                                          &err) == UNITAS_SCRIPT_OK) {
        std::printf("  [OK] loaded UnityEngine.CoreModule (handle=%llu)\n",
                    static_cast<unsigned long long>(asm_core));
        runtime.register_loaded_assembly("UnityEngine.CoreModule", asm_core);
    }

    unitas::UnityObjectBridge obj_bridge;
    if (auto br = obj_bridge.register_icalls(host, &assets, asm_core); !br) {
        std::fprintf(stderr, "UnityObjectBridge failed: %s\n", br.error().message.c_str());
        runtime.shutdown();
        host->vtable->destroy(host);
        return 1;
    }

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

    // Verify class & method lookup + actual managed execution on real assemblies.
    unitas_vm_assembly_t asm_mscorlib = 0;
    if (host->vtable->load_assembly_bytes(host, "mscorlib", nullptr, 0, &asm_mscorlib, &err) ==
        UNITAS_SCRIPT_OK) {
        unitas_vm_class_t cls_int = 0;
        if (host->vtable->find_class(host, asm_mscorlib, "System", "Int32", &cls_int) ==
            UNITAS_SCRIPT_OK) {
            unitas_vm_method_t m_parse = 0;
            if (host->vtable->find_method(host, cls_int, "Parse", 1u, &m_parse) ==
                UNITAS_SCRIPT_OK) {
                unitas_value_t arg{};
                arg.kind = UNITAS_VAL_UTF8_VIEW;
                arg.as.utf8 = {"12345", 5u};
                unitas_value_t res{};
                err_buf[0] = '\0';
                const auto ir = host->vtable->invoke_method(
                    host, m_parse, UNITAS_VM_HANDLE_NULL, 1u, &arg, &res, &err);
                if (ir == UNITAS_SCRIPT_OK) {
                    std::printf("  [EXEC] System.Int32.Parse(\"12345\") = %d (kind=%d)\n",
                                res.as.i32, static_cast<int>(res.kind));
                } else {
                    std::printf("  [EXEC ERR] System.Int32.Parse: status=%d %s\n",
                                static_cast<int>(ir), err_buf);
                }
            }
        }

        unitas_vm_class_t cls_obj = 0;
        if (host->vtable->find_class(host, asm_mscorlib, "System", "Object", &cls_obj) ==
            UNITAS_SCRIPT_OK) {
            unitas_vm_object_t obj = UNITAS_VM_HANDLE_NULL;
            err_buf[0] = '\0';
            if (host->vtable->create_object(host, cls_obj, &obj, &err) == UNITAS_SCRIPT_OK &&
                obj != UNITAS_VM_HANDLE_NULL) {
                unitas_vm_gc_handle_t gh = UNITAS_VM_HANDLE_NULL;
                if (host->vtable->retain_handle(host, obj, 0, &gh) == UNITAS_SCRIPT_OK) {
                    unitas_vm_object_t resolved = UNITAS_VM_HANDLE_NULL;
                    (void)host->vtable->resolve_handle(host, gh, &resolved);
                    std::printf("  [OBJ] create_object+retain/resolve ok=%d\n",
                                resolved == obj ? 1 : 0);
                    (void)host->vtable->release_handle(host, gh);
                }
            } else {
                std::printf("  [OBJ ERR] create_object: %s\n", err_buf);
            }
        }
    }

    // Test Newtonsoft.Json.JsonConvert::SerializeObject(object) from the real game DLL.
    unitas_vm_assembly_t asm_json = 0;
    if (host->vtable->load_assembly_bytes(host, "Newtonsoft.Json", nullptr, 0, &asm_json, &err) ==
        UNITAS_SCRIPT_OK) {
        unitas_vm_class_t cls_jc = 0;
        if (host->vtable->find_class(host, asm_json, "Newtonsoft.Json", "JsonConvert", &cls_jc) ==
            UNITAS_SCRIPT_OK) {
            unitas_vm_method_t m_ser = 0;
            if (host->vtable->find_method(host, cls_jc, "SerializeObject", 1u, &m_ser) ==
                UNITAS_SCRIPT_OK) {
                unitas_value_t arg{};
                arg.kind = UNITAS_VAL_UTF8_VIEW;
                arg.as.utf8 = {"hello_unitas", 12u};
                unitas_value_t res{};
                err_buf[0] = '\0';
                const auto ir = host->vtable->invoke_method(
                    host, m_ser, UNITAS_VM_HANDLE_NULL, 1u, &arg, &res, &err);
                int32_t out_len = -1;
                if (ir == UNITAS_SCRIPT_OK && res.kind == UNITAS_VAL_OBJECT && res.as.obj != 0) {
                    unitas_vm_class_t cls_str = 0;
                    unitas_vm_method_t m_len = 0;
                    if (host->vtable->find_class(host, asm_mscorlib, "System", "String", &cls_str) ==
                            UNITAS_SCRIPT_OK &&
                        host->vtable->find_method(host, cls_str, "get_Length", 0u, &m_len) ==
                            UNITAS_SCRIPT_OK) {
                        unitas_value_t len_res{};
                        if (host->vtable->invoke_method(host, m_len, res.as.obj, 0u, nullptr,
                                                        &len_res, &err) == UNITAS_SCRIPT_OK) {
                            out_len = len_res.as.i32;
                        }
                    }
                }
                std::printf("  [EXEC] Newtonsoft.Json.JsonConvert.SerializeObject(\"hello_unitas\") -> status=%d str_len=%d %s\n",
                            static_cast<int>(ir), out_len, err_buf);
            }
        }
    }

    // Initialize Unity's main-thread SynchronizationContext so async continuations run
    // synchronously on the main thread when pumped via ExecuteTasks().
    unitas_vm_class_t cls_sync = 0;
    unitas_vm_method_t m_sync_init = 0;
    unitas_vm_method_t m_sync_exec = 0;
    if (host->vtable->find_class(host, asm_core, "UnityEngine", "UnitySynchronizationContext",
                                 &cls_sync) == UNITAS_SCRIPT_OK) {
        if (host->vtable->find_method(host, cls_sync, "InitializeSynchronizationContext", 0u,
                                      &m_sync_init) == UNITAS_SCRIPT_OK) {
            err_buf[0] = '\0';
            const auto sr = host->vtable->invoke_method(host, m_sync_init, UNITAS_VM_HANDLE_NULL,
                                                        0u, nullptr, nullptr, &err);
            std::printf("  [SYNC] InitializeSynchronizationContext -> status=%d %s\n",
                        static_cast<int>(sr), err_buf);
        }
        (void)host->vtable->find_method(host, cls_sync, "ExecuteTasks", 0u, &m_sync_exec);
    }

    unitas_vm_assembly_t asm_nani = 0;
    if (host->vtable->load_assembly_bytes(host, "Elringus.Naninovel.Runtime", nullptr, 0,
                                          &asm_nani, &err) == UNITAS_SCRIPT_OK) {
        unitas_vm_class_t cls = 0;
        if (host->vtable->find_class(host, asm_nani, "Naninovel", "RuntimeInitializer", &cls) ==
            UNITAS_SCRIPT_OK) {
            unitas_vm_method_t m_sub = 0;
            if (host->vtable->find_method(host, cls, "OnSubsystemRegistration", 0u, &m_sub) ==
                UNITAS_SCRIPT_OK) {
                err_buf[0] = '\0';
                const auto sr = host->vtable->invoke_method(host, m_sub, UNITAS_VM_HANDLE_NULL, 0u,
                                                            nullptr, nullptr, &err);
                std::printf("  [EXEC] OnSubsystemRegistration -> status=%d %s\n",
                            static_cast<int>(sr), err_buf);
            }
            unitas_vm_method_t m = 0;
            const auto ms =
                host->vtable->find_method(host, cls, "OnApplicationLoaded", 0u, &m);
            std::printf("  [PROBE] Naninovel.RuntimeInitializer::OnApplicationLoaded -> status=%d\n",
                        static_cast<int>(ms));
            if (ms == UNITAS_SCRIPT_OK) {
                err_buf[0] = '\0';
                const auto ir = host->vtable->invoke_method(
                    host, m, UNITAS_VM_HANDLE_NULL, 0u, nullptr, nullptr, &err);
                std::printf("  [EXEC] OnApplicationLoaded -> status=%d %s\n",
                            static_cast<int>(ir), err_buf);
                if (m_sync_exec != 0) {
                    unitas_vm_class_t cls_aw = 0;
                    unitas_vm_method_t m_aw_upd = 0;
                    if (host->vtable->find_class(host, asm_core, "UnityEngine", "Awaitable",
                                                 &cls_aw) == UNITAS_SCRIPT_OK) {
                        (void)host->vtable->find_method(host, cls_aw, "OnUpdate", 0u, &m_aw_upd);
                    }
                    for (int pump = 0; pump < 5; ++pump) {
                        (void)runtime.step_frame(1.0f / 60.0f);
                        if (m_aw_upd != 0) {
                            (void)host->vtable->invoke_method(host, m_aw_upd, UNITAS_VM_HANDLE_NULL,
                                                              0u, nullptr, nullptr, &err);
                        }
                        err_buf[0] = '\0';
                        const auto pr = host->vtable->invoke_method(
                            host, m_sync_exec, UNITAS_VM_HANDLE_NULL, 0u, nullptr, nullptr, &err);
                        std::printf("  [SYNC] ExecuteTasks[%d] -> status=%d %s\n", pump,
                                    static_cast<int>(pr), err_buf);
                        if (pr != UNITAS_SCRIPT_OK) break;
                    }
                }
            }
            // Also invoke Initialize(null, null, default) directly to capture un-wrapped traces.
            unitas_vm_method_t m_init3 = 0;
            if (host->vtable->find_method(host, cls, "Initialize", 3u, &m_init3) ==
                UNITAS_SCRIPT_OK) {
                unitas_value_t nulls[3]{};
                for (auto& a : nulls) {
                    a.kind = UNITAS_VAL_OBJECT;
                    a.as.obj = UNITAS_VM_HANDLE_NULL;
                }
                unitas_value_t init_res{};
                err_buf[0] = '\0';
                const auto ir2 = host->vtable->invoke_method(
                    host, m_init3, UNITAS_VM_HANDLE_NULL, 3u, nulls, &init_res, &err);
                std::printf("  [EXEC] Initialize(3) -> status=%d %s\n",
                            static_cast<int>(ir2), err_buf);
            }
        } else {
            std::printf("  [PROBE] Naninovel.RuntimeInitializer class not found\n");
        }
    }

    unitas_script_stats_t stats{};
    if (host->vtable->get_stats(host, &stats) == UNITAS_SCRIPT_OK) {
        std::printf("  [STATS] assemblies=%llu method_invokes=%llu icall_invokes=%llu\n",
                    static_cast<unsigned long long>(stats.loaded_assemblies),
                    static_cast<unsigned long long>(stats.method_invokes),
                    static_cast<unsigned long long>(stats.icall_invokes));
    }

    // Test GC stepping.
    if (host->vtable->collect_garbage(host, 1) == UNITAS_SCRIPT_OK) {
        std::printf("  [OK] incremental GC cycle completed\n");
    }

    obj_bridge.release_all(host);
    runtime.shutdown();
    host->vtable->destroy(host);
    return 0;
}
