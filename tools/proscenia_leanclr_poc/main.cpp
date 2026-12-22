#include "leanclr_backend.h"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: proscenia_leanclr_poc <managed_dir> <bcl_dir>\n");
        return 2;
    }

    proscenia_script_host_t* host = nullptr;
    char err_buf[2048] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    const auto* desc = proscenia_leanclr_backend_descriptor();
    std::printf("backend=%s abi=%u caps=0x%x\n", desc->backend_name, desc->abi_version,
                desc->capabilities);

    if (desc->create_host(&host, &err) != PROSCENIA_SCRIPT_OK) {
        std::fprintf(stderr, "create_host failed: %s\n", err_buf);
        return 1;
    }

    proscenia::Runtime runtime(host);
    proscenia::RuntimeConfig cfg{};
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
    proscenia::AssetDatabase assets(data_dir);
    if (auto gi = assets.load_global_indices(); gi) {
        std::printf("  [ASSETS] loaded ResourceManager entries=%zu from %s\n",
                    assets.resource_entry_count(), data_dir.c_str());
    } else {
        std::printf("  [ASSETS] load_global_indices skipped: %s\n", gi.error().message.c_str());
    }

    proscenia_vm_assembly_t asm_core = 0;
    if (host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr, 0, &asm_core,
                                          &err) == PROSCENIA_SCRIPT_OK) {
        std::printf("  [OK] loaded UnityEngine.CoreModule (handle=%llu)\n",
                    static_cast<unsigned long long>(asm_core));
        runtime.register_loaded_assembly("UnityEngine.CoreModule", asm_core);
    }

    proscenia::UnityObjectBridge obj_bridge;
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
        proscenia_vm_assembly_t asm_h = 0;
        const auto st =
            host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &asm_h, &err);
        if (st == PROSCENIA_SCRIPT_OK) {
            std::printf("  [OK] loaded %s (handle=%llu)\n", name.c_str(),
                        static_cast<unsigned long long>(asm_h));
            runtime.register_loaded_assembly(name, asm_h);
        } else {
            std::printf("  [ERR] %s: %s\n", name.c_str(), err_buf);
        }
    }

    // Verify class & method lookup + actual managed execution on real assemblies.
    proscenia_vm_assembly_t asm_mscorlib = 0;
    if (host->vtable->load_assembly_bytes(host, "mscorlib", nullptr, 0, &asm_mscorlib, &err) ==
        PROSCENIA_SCRIPT_OK) {
        proscenia_vm_class_t cls_int = 0;
        if (host->vtable->find_class(host, asm_mscorlib, "System", "Int32", &cls_int) ==
            PROSCENIA_SCRIPT_OK) {
            proscenia_vm_method_t m_parse = 0;
            if (host->vtable->find_method(host, cls_int, "Parse", 1u, &m_parse) ==
                PROSCENIA_SCRIPT_OK) {
                proscenia_value_t arg{};
                arg.kind = PROSCENIA_VAL_UTF8_VIEW;
                arg.as.utf8 = {"12345", 5u};
                proscenia_value_t res{};
                err_buf[0] = '\0';
                const auto ir = host->vtable->invoke_method(
                    host, m_parse, PROSCENIA_VM_HANDLE_NULL, 1u, &arg, &res, &err);
                if (ir == PROSCENIA_SCRIPT_OK) {
                    std::printf("  [EXEC] System.Int32.Parse(\"12345\") = %d (kind=%d)\n",
                                res.as.i32, static_cast<int>(res.kind));
                } else {
                    std::printf("  [EXEC ERR] System.Int32.Parse: status=%d %s\n",
                                static_cast<int>(ir), err_buf);
                }
            }
        }

        proscenia_vm_class_t cls_obj = 0;
        if (host->vtable->find_class(host, asm_mscorlib, "System", "Object", &cls_obj) ==
            PROSCENIA_SCRIPT_OK) {
            proscenia_vm_object_t obj = PROSCENIA_VM_HANDLE_NULL;
            err_buf[0] = '\0';
            if (host->vtable->create_object(host, cls_obj, &obj, &err) == PROSCENIA_SCRIPT_OK &&
                obj != PROSCENIA_VM_HANDLE_NULL) {
                proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
                if (host->vtable->retain_handle(host, obj, 0, &gh) == PROSCENIA_SCRIPT_OK) {
                    proscenia_vm_object_t resolved = PROSCENIA_VM_HANDLE_NULL;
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
    proscenia_vm_assembly_t asm_json = 0;
    if (host->vtable->load_assembly_bytes(host, "Newtonsoft.Json", nullptr, 0, &asm_json, &err) ==
        PROSCENIA_SCRIPT_OK) {
        proscenia_vm_class_t cls_jc = 0;
        if (host->vtable->find_class(host, asm_json, "Newtonsoft.Json", "JsonConvert", &cls_jc) ==
            PROSCENIA_SCRIPT_OK) {
            proscenia_vm_method_t m_ser = 0;
            if (host->vtable->find_method(host, cls_jc, "SerializeObject", 1u, &m_ser) ==
                PROSCENIA_SCRIPT_OK) {
                proscenia_value_t arg{};
                arg.kind = PROSCENIA_VAL_UTF8_VIEW;
                arg.as.utf8 = {"hello_proscenia", 12u};
                proscenia_value_t res{};
                err_buf[0] = '\0';
                const auto ir = host->vtable->invoke_method(
                    host, m_ser, PROSCENIA_VM_HANDLE_NULL, 1u, &arg, &res, &err);
                int32_t out_len = -1;
                if (ir == PROSCENIA_SCRIPT_OK && res.kind == PROSCENIA_VAL_OBJECT && res.as.obj != 0) {
                    proscenia_vm_class_t cls_str = 0;
                    proscenia_vm_method_t m_len = 0;
                    if (host->vtable->find_class(host, asm_mscorlib, "System", "String", &cls_str) ==
                            PROSCENIA_SCRIPT_OK &&
                        host->vtable->find_method(host, cls_str, "get_Length", 0u, &m_len) ==
                            PROSCENIA_SCRIPT_OK) {
                        proscenia_value_t len_res{};
                        if (host->vtable->invoke_method(host, m_len, res.as.obj, 0u, nullptr,
                                                        &len_res, &err) == PROSCENIA_SCRIPT_OK) {
                            out_len = len_res.as.i32;
                        }
                    }
                }
                std::printf("  [EXEC] Newtonsoft.Json.JsonConvert.SerializeObject(\"hello_proscenia\") -> status=%d str_len=%d %s\n",
                            static_cast<int>(ir), out_len, err_buf);
            }
        }
    }

    // Probe Live2D.Cubism P/Invoke through PurismCore v5 when linked.
    proscenia_vm_assembly_t asm_l2d = 0;
    if (host->vtable->load_assembly_bytes(host, "Live2D.Cubism", nullptr, 0, &asm_l2d, &err) ==
        PROSCENIA_SCRIPT_OK) {
        proscenia_vm_class_t cls_cub = 0;
        proscenia_vm_method_t m_ver = 0;
        const auto fc_st = host->vtable->find_class(host, asm_l2d, "Live2D.Cubism.Core.Unmanaged",
                                                    "CubismCoreDll", &cls_cub);
        const auto fm_st = (fc_st == PROSCENIA_SCRIPT_OK)
                               ? host->vtable->find_method(host, cls_cub, "GetVersion", 0u, &m_ver)
                               : PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        std::printf("  [LIVE2D] probe find_class=%d find_method=%d\n", static_cast<int>(fc_st),
                    static_cast<int>(fm_st));
        if (fc_st == PROSCENIA_SCRIPT_OK && fm_st == PROSCENIA_SCRIPT_OK) {
            proscenia_value_t ver_res{};
            err_buf[0] = '\0';
            const auto vr = host->vtable->invoke_method(host, m_ver, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                        nullptr, &ver_res, &err);
            std::printf("  [LIVE2D] CubismCoreDll.GetVersion() -> status=%d version=0x%08x %s\n",
                        static_cast<int>(vr), ver_res.as.u32, err_buf);
            proscenia_vm_method_t m_moc = 0;
            if (host->vtable->find_method(host, cls_cub, "GetLatestMocVersion", 0u, &m_moc) ==
                PROSCENIA_SCRIPT_OK) {
                proscenia_value_t moc_res{};
                err_buf[0] = '\0';
                const auto mr = host->vtable->invoke_method(host, m_moc, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                            nullptr, &moc_res, &err);
                std::printf("  [LIVE2D] CubismCoreDll.GetLatestMocVersion() -> status=%d moc=0x%08x %s\n",
                            static_cast<int>(mr), moc_res.as.u32, err_buf);
            }
        }
    }

    // Initialize Unity's main-thread SynchronizationContext so async continuations run
    // synchronously on the main thread when pumped via ExecuteTasks().
    proscenia_vm_class_t cls_sync = 0;
    proscenia_vm_method_t m_sync_init = 0;
    proscenia_vm_method_t m_sync_exec = 0;
    if (host->vtable->find_class(host, asm_core, "UnityEngine", "UnitySynchronizationContext",
                                 &cls_sync) == PROSCENIA_SCRIPT_OK) {
        if (host->vtable->find_method(host, cls_sync, "InitializeSynchronizationContext", 0u,
                                      &m_sync_init) == PROSCENIA_SCRIPT_OK) {
            err_buf[0] = '\0';
            const auto sr = host->vtable->invoke_method(host, m_sync_init, PROSCENIA_VM_HANDLE_NULL,
                                                        0u, nullptr, nullptr, &err);
            std::printf("  [SYNC] InitializeSynchronizationContext -> status=%d %s\n",
                        static_cast<int>(sr), err_buf);
        }
        (void)host->vtable->find_method(host, cls_sync, "ExecuteTasks", 0u, &m_sync_exec);
    }
    // Bind UnitySynchronizationContext to Awaitable so async continuations execute on main thread.
    {
        proscenia_vm_class_t cls_sc = 0, cls_aw_init = 0;
        proscenia_vm_method_t m_cur = 0, m_set_sc = 0;
        if (host->vtable->find_class(host, asm_mscorlib, "System.Threading",
                                     "SynchronizationContext", &cls_sc) == PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls_sc, "get_Current", 0u, &m_cur) ==
                PROSCENIA_SCRIPT_OK &&
            host->vtable->find_class(host, asm_core, "UnityEngine", "Awaitable",
                                     &cls_aw_init) == PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls_aw_init, "SetSynchronizationContext", 1u,
                                      &m_set_sc) == PROSCENIA_SCRIPT_OK) {
            proscenia_value_t cur_sc{};
            if (host->vtable->invoke_method(host, m_cur, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                            &cur_sc, &err) == PROSCENIA_SCRIPT_OK &&
                cur_sc.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                (void)host->vtable->invoke_method(host, m_set_sc, PROSCENIA_VM_HANDLE_NULL, 1u,
                                                  &cur_sc, nullptr, &err);
            }
        }
    }

    proscenia_vm_assembly_t asm_nani = 0;
    if (host->vtable->load_assembly_bytes(host, "Elringus.Naninovel.Runtime", nullptr, 0,
                                          &asm_nani, &err) == PROSCENIA_SCRIPT_OK) {
        proscenia_vm_class_t cls = 0;
        if (host->vtable->find_class(host, asm_nani, "Naninovel", "RuntimeInitializer", &cls) ==
            PROSCENIA_SCRIPT_OK) {
            proscenia_vm_method_t m_sub = 0;
            if (host->vtable->find_method(host, cls, "OnSubsystemRegistration", 0u, &m_sub) ==
                PROSCENIA_SCRIPT_OK) {
                err_buf[0] = '\0';
                const auto sr = host->vtable->invoke_method(host, m_sub, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                            nullptr, nullptr, &err);
                std::printf("  [EXEC] OnSubsystemRegistration -> status=%d %s\n",
                            static_cast<int>(sr), err_buf);
            }
            proscenia_vm_method_t m = 0;
            const auto ms =
                host->vtable->find_method(host, cls, "OnApplicationLoaded", 0u, &m);
            std::printf("  [PROBE] Naninovel.RuntimeInitializer::OnApplicationLoaded -> status=%d\n",
                        static_cast<int>(ms));
            if (ms == PROSCENIA_SCRIPT_OK) {
                (void)runtime.step_frame(1.0f / 60.0f);
                err_buf[0] = '\0';
                const auto ir = host->vtable->invoke_method(
                    host, m, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr, nullptr, &err);
                std::printf("  [EXEC] OnApplicationLoaded -> status=%d %s\n",
                            static_cast<int>(ir), err_buf);
                if (m_sync_exec != 0) {
                    proscenia_vm_class_t cls_aw = 0;
                    proscenia_vm_method_t m_aw_upd = 0;
                    proscenia_vm_method_t m_aw_eof = 0;
                    if (host->vtable->find_class(host, asm_core, "UnityEngine", "Awaitable",
                                                 &cls_aw) == PROSCENIA_SCRIPT_OK) {
                        (void)host->vtable->find_method(host, cls_aw, "OnUpdate", 0u, &m_aw_upd);
                        (void)host->vtable->find_method(host, cls_aw, "OnEndOfFrame", 0u,
                                                        &m_aw_eof);
                    }
                    // Also invoke OnLateUpdate / OnFixedUpdate on Awaitable if present.
                    proscenia_vm_method_t m_aw_fixed = 0;
                    if (cls_aw != 0) {
                        (void)host->vtable->find_method(host, cls_aw, "OnFixedUpdate", 0u,
                                                        &m_aw_fixed);
                    }
                    std::printf("  [LOOP] m_aw_fixed=%llu\n",
                                static_cast<unsigned long long>(m_aw_fixed));
                    proscenia_vm_class_t cls_eng_loop = 0;
                    proscenia_vm_method_t m_inited_loop = 0;
                    proscenia_vm_method_t m_initing_loop = 0;
                    proscenia_vm_method_t m_beh = 0;
                    if (host->vtable->find_class(host, asm_nani, "Naninovel", "Engine",
                                                 &cls_eng_loop) == PROSCENIA_SCRIPT_OK) {
                        (void)host->vtable->find_method(host, cls_eng_loop, "get_Behaviour", 0u,
                                                        &m_beh);
                        (void)host->vtable->find_method(host, cls_eng_loop, "get_Initialized", 0u,
                                                        &m_inited_loop);
                        (void)host->vtable->find_method(host, cls_eng_loop, "get_Initializing", 0u,
                                                        &m_initing_loop);
                    }
                    proscenia_vm_object_t eng_beh = PROSCENIA_VM_HANDLE_NULL;
                    if (m_beh != 0) {
                        proscenia_value_t bv{};
                        if (host->vtable->invoke_method(host, m_beh, PROSCENIA_VM_HANDLE_NULL, 0u,
                                                        nullptr, &bv, &err) == PROSCENIA_SCRIPT_OK) {
                            eng_beh = bv.as.obj;
                            std::printf("  [LOOP] Engine.Behaviour=%llu\n",
                                        static_cast<unsigned long long>(eng_beh));
                        }
                    }
                    std::printf("  [LOOP] m_aw_upd=%llu m_aw_eof=%llu m_sync_exec=%llu\n",
                                static_cast<unsigned long long>(m_aw_upd),
                                static_cast<unsigned long long>(m_aw_eof),
                                static_cast<unsigned long long>(m_sync_exec));
                    proscenia_vm_class_t cls_thread = 0;
                    proscenia_vm_method_t m_sleep = 0;
                    if (host->vtable->find_class(host, asm_mscorlib, "System.Threading", "Thread",
                                                 &cls_thread) == PROSCENIA_SCRIPT_OK) {
                        (void)host->vtable->find_method(host, cls_thread, "Sleep", 1u, &m_sleep);
                    }
                    for (int pump = 0; pump < 120; ++pump) {
                        if (pump < 20) {
                            if (m_sleep != 0) {
                                proscenia_value_t ms_arg{};
                                ms_arg.kind = PROSCENIA_VAL_I32;
                                ms_arg.as.i32 = 5;
                                (void)host->vtable->invoke_method(host, m_sleep,
                                                                  PROSCENIA_VM_HANDLE_NULL, 1u,
                                                                  &ms_arg, nullptr, &err);
                            } else {
                                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                            }
                        }
                        (void)runtime.step_frame(1.0f / 60.0f);
                        obj_bridge.pump_async_operations(host);
                        obj_bridge.tick_behaviour_update(host);
                        if (m_aw_upd != 0) {
                            err_buf[0] = '\0';
                            const auto ur = host->vtable->invoke_method(
                                host, m_aw_upd, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr, nullptr, &err);
                            if (ur != PROSCENIA_SCRIPT_OK) {
                                std::printf("  [AW_UPD] err=%d %s\n", static_cast<int>(ur),
                                            err_buf);
                            }
                        }
                        if (m_aw_eof != 0) {
                            err_buf[0] = '\0';
                            const auto er = host->vtable->invoke_method(
                                host, m_aw_eof, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr, nullptr, &err);
                            if (er != PROSCENIA_SCRIPT_OK) {
                                std::printf("  [AW_EOF] err=%d %s\n", static_cast<int>(er),
                                            err_buf);
                            }
                        }
                        err_buf[0] = '\0';
                        const auto pr = host->vtable->invoke_method(
                            host, m_sync_exec, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr, nullptr, &err);
                        int32_t inited = 0, initing = 0;
                        if (m_inited_loop != 0) {
                            proscenia_value_t fv{};
                            if (host->vtable->invoke_method(host, m_inited_loop,
                                                            PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                                            &fv, &err) == PROSCENIA_SCRIPT_OK) {
                                inited = fv.as.b;
                            }
                        }
                        if (m_initing_loop != 0) {
                            proscenia_value_t fv{};
                            if (host->vtable->invoke_method(host, m_initing_loop,
                                                            PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                                            &fv, &err) == PROSCENIA_SCRIPT_OK) {
                                initing = fv.as.b;
                            }
                        }
                        std::printf(
                            "  [SYNC] ExecuteTasks[%d] -> status=%d initialized=%d initializing=%d "
                            "%s\n",
                            pump, static_cast<int>(pr), inited, initing, err_buf);
                        if (pr != PROSCENIA_SCRIPT_OK) break;
                        if (inited != 0) break;
                    }
                }
            }
            // Also check Engine.Initialized after pumping ExecuteTasks!
            proscenia_vm_class_t cls_eng = 0;
            proscenia_vm_method_t m_inited = 0;
            if (host->vtable->find_class(host, asm_nani, "Naninovel", "Engine", &cls_eng) ==
                    PROSCENIA_SCRIPT_OK &&
                host->vtable->find_method(host, cls_eng, "get_Initialized", 0u, &m_inited) ==
                    PROSCENIA_SCRIPT_OK) {
                proscenia_value_t init_flag{};
                err_buf[0] = '\0';
                const auto er = host->vtable->invoke_method(host, m_inited, PROSCENIA_VM_HANDLE_NULL,
                                                            0u, nullptr, &init_flag, &err);
                std::printf("  [CHECK] Naninovel.Engine.Initialized -> status=%d value=%d %s\n",
                            static_cast<int>(er), init_flag.as.b, err_buf);
            }
            // Also invoke Initialize(null, null, default) directly to capture un-wrapped traces.
            proscenia_vm_method_t m_init3 = 0;
            if (host->vtable->find_method(host, cls, "Initialize", 3u, &m_init3) ==
                PROSCENIA_SCRIPT_OK) {
                proscenia_value_t nulls[3]{};
                for (auto& a : nulls) {
                    a.kind = PROSCENIA_VAL_OBJECT;
                    a.as.obj = PROSCENIA_VM_HANDLE_NULL;
                }
                proscenia_value_t init_res{};
                err_buf[0] = '\0';
                const auto ir2 = host->vtable->invoke_method(
                    host, m_init3, PROSCENIA_VM_HANDLE_NULL, 3u, nulls, &init_res, &err);
                std::printf("  [EXEC] Initialize(3) -> status=%d obj=%llu %s\n",
                            static_cast<int>(ir2), static_cast<unsigned long long>(init_res.as.obj),
                            err_buf);
                if (ir2 == PROSCENIA_SCRIPT_OK && init_res.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                    proscenia_vm_class_t cls_aw = 0;
                    proscenia_vm_method_t m_done = 0;
                    if (host->vtable->find_class(host, asm_core, "UnityEngine", "Awaitable",
                                                 &cls_aw) == PROSCENIA_SCRIPT_OK &&
                        host->vtable->find_method(host, cls_aw, "get_IsCompleted", 0u, &m_done) ==
                            PROSCENIA_SCRIPT_OK) {
                        proscenia_value_t done_v{};
                        (void)host->vtable->invoke_method(host, m_done, init_res.as.obj, 0u,
                                                          nullptr, &done_v, &err);
                        std::printf("  [CHECK] Initialize(3).IsCompleted=%d\n", done_v.as.b);
                    }
                }
            }
        } else {
            std::printf("  [PROBE] Naninovel.RuntimeInitializer class not found\n");
        }
    }

    proscenia_script_stats_t stats{};
    if (host->vtable->get_stats(host, &stats) == PROSCENIA_SCRIPT_OK) {
        std::printf("  [STATS] assemblies=%llu method_invokes=%llu icall_invokes=%llu\n",
                    static_cast<unsigned long long>(stats.loaded_assemblies),
                    static_cast<unsigned long long>(stats.method_invokes),
                    static_cast<unsigned long long>(stats.icall_invokes));
    }

    // Test GC stepping.
    if (host->vtable->collect_garbage(host, 1) == PROSCENIA_SCRIPT_OK) {
        std::printf("  [OK] incremental GC cycle completed\n");
    }

    obj_bridge.release_all(host);
    runtime.shutdown();
    host->vtable->destroy(host);
    return 0;
}
