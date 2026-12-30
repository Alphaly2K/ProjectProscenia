#include "test_harness.hpp"

#include "mock_script_backend.h"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>

namespace {

proscenia_script_status_t scripted_move(proscenia_script_host_t* host, proscenia_vm_object_t, uint32_t,
                                     const proscenia_value_t*, proscenia_value_t* out_res, void*) {
    proscenia_value_t create_arg{};
    create_arg.kind = PROSCENIA_VAL_UTF8_VIEW;
    create_arg.as.utf8 = {"ScriptedNode", 12};

    proscenia_value_t go_val{};
    if (host->vtable->invoke_icall(host, "UnityEngine.GameObject::Internal_CreateGameObject", 1,
                                   &create_arg, &go_val, nullptr) != PROSCENIA_SCRIPT_OK) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }

    proscenia_value_t tr_val{};
    if (host->vtable->invoke_icall(host, "UnityEngine.GameObject::get_transform", 1, &go_val,
                                   &tr_val, nullptr) != PROSCENIA_SCRIPT_OK) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }

    proscenia_value_t dt_val{};
    if (host->vtable->invoke_icall(host, "UnityEngine.Time::get_deltaTime", 0, nullptr, &dt_val,
                                   nullptr) != PROSCENIA_SCRIPT_OK) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }

    proscenia_value_t pos_args[2]{};
    pos_args[0] = tr_val;
    pos_args[1].kind = PROSCENIA_VAL_VEC3;
    pos_args[1].as.v3 = {dt_val.as.f32 * 100.0f, 5.0f, -2.0f};
    if (host->vtable->invoke_icall(host, "UnityEngine.Transform::set_localPosition", 2, pos_args,
                                   nullptr, nullptr) != PROSCENIA_SCRIPT_OK) {
        return PROSCENIA_SCRIPT_ERR_INTERNAL;
    }

    if (out_res) {
        *out_res = tr_val;
    }
    return PROSCENIA_SCRIPT_OK;
}

} // namespace

void register_script_abi_tests() {
    proscenia::test::register_test("script_abi.rejects_jit_only_backend", [] {
        proscenia_script_host_vtable_t jit_vt{};
        jit_vt.struct_size = static_cast<uint32_t>(sizeof(jit_vt));
        jit_vt.abi_version = PROSCENIA_SCRIPT_ABI_VERSION;
        jit_vt.backend_name = "fake_jit_only";
        jit_vt.capabilities = PROSCENIA_SCRIPT_CAP_CIL_ASSEMBLIES; // Missing PROSCENIA_SCRIPT_CAP_NO_JIT

        proscenia_script_host_t fake_host{&jit_vt, nullptr};
        proscenia::Runtime runtime(&fake_host);
        proscenia::RuntimeConfig cfg;
        cfg.forbid_jit = true;
        auto res = runtime.initialize(cfg);
        PROSCENIA_EXPECT(!res.has_value());
        PROSCENIA_EXPECT(res.error().code == proscenia::ErrorCode::JitForbidden);
    });

    proscenia::test::register_test("script_abi.rejects_abi_version_mismatch", [] {
        proscenia_script_host_vtable_t bad_vt{};
        bad_vt.struct_size = static_cast<uint32_t>(sizeof(bad_vt));
        bad_vt.abi_version = PROSCENIA_SCRIPT_ABI_VERSION + 99u;
        bad_vt.backend_name = "future_abi";
        bad_vt.capabilities = PROSCENIA_SCRIPT_CAP_NO_JIT;

        proscenia_script_host_t bad_host{&bad_vt, nullptr};
        proscenia::Runtime runtime(&bad_host);
        auto res = runtime.initialize(proscenia::RuntimeConfig{});
        PROSCENIA_EXPECT(!res.has_value());
        PROSCENIA_EXPECT(res.error().code == proscenia::ErrorCode::AbiMismatch);
    });

    proscenia::test::register_test("script_abi.end_to_end_icall_roundtrip", [] {
        proscenia_script_host_t* host = nullptr;
        const auto* desc = proscenia_mock_backend_descriptor();
        PROSCENIA_EXPECT(desc->abi_version == PROSCENIA_SCRIPT_ABI_VERSION);
        PROSCENIA_EXPECT(desc->create_host(&host, nullptr) == PROSCENIA_SCRIPT_OK);

        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_h = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "Assembly-CSharp", nullptr, 0, &asm_h,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_h, "", "Mover", &cls) ==
                      PROSCENIA_SCRIPT_OK);
        proscenia_vm_method_t m_upd = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_method(host, cls, "Update", 0, scripted_move, nullptr,
                                                  &m_upd) == PROSCENIA_SCRIPT_OK);

        proscenia_vm_object_t obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls, &obj, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_gc_handle_t handle = 0;
        PROSCENIA_EXPECT(host->vtable->retain_handle(host, obj, 0, &handle) == PROSCENIA_SCRIPT_OK);

        const auto owner = runtime.world().create_game_object("Driver");
        const auto comp = runtime.world().add_behaviour(owner, "Mover");
        auto* slot = runtime.world().find_behaviour(comp);
        PROSCENIA_EXPECT(slot != nullptr);
        slot->vm_handle = handle;
        slot->update_method = m_upd;

        PROSCENIA_EXPECT(runtime.step_frame(0.25f).has_value());
        const auto spawned = runtime.world().find_game_object_by_name("ScriptedNode");
        PROSCENIA_EXPECT(spawned != proscenia::kNullInstanceId);
        const auto* tr = runtime.world().transform_of(spawned);
        PROSCENIA_EXPECT(tr != nullptr);
        const auto wp = runtime.world().world_position(tr->id);
        PROSCENIA_EXPECT_NEAR(wp.x, 25.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(wp.y, 5.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(wp.z, -2.0f, 1e-4f);

        proscenia_script_stats_t stats{};
        PROSCENIA_EXPECT(host->vtable->get_stats(host, &stats) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(stats.method_invokes == 1u);
        PROSCENIA_EXPECT(stats.icall_invokes == 4u);

        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.runtime_init_phase_dispatch", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                      PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_h = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "Elringus.Naninovel.Runtime",
                                                        nullptr, 0, &asm_h,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
        runtime.register_loaded_assembly("Elringus.Naninovel.Runtime", asm_h);

        proscenia_vm_class_t cls = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_h, "Naninovel", "RuntimeInitializer",
                                                 &cls) == PROSCENIA_SCRIPT_OK);

        int calls = 0;
        proscenia_vm_method_t m_init = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                          host, cls, "OnApplicationLoaded", 0,
                          +[](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                              const proscenia_value_t*, proscenia_value_t* out_res,
                              void* ud) -> proscenia_script_status_t {
                              ++(*static_cast<int*>(ud));
                              if (out_res) out_res->kind = PROSCENIA_VAL_VOID;
                              return PROSCENIA_SCRIPT_OK;
                          },
                          &calls, &m_init) == PROSCENIA_SCRIPT_OK);

        std::vector<proscenia::RuntimeInitEntry> entries{
            {"Elringus.Naninovel.Runtime", "Naninovel", "RuntimeInitializer",
             "OnApplicationLoaded", static_cast<int32_t>(proscenia::RuntimeInitLoadType::AfterSceneLoad),
             false},
            {"MissingAsm", "", "Nope", "Nope",
             static_cast<int32_t>(proscenia::RuntimeInitLoadType::BeforeSceneLoad), false},
        };

        auto before =
            runtime.dispatch_runtime_init_phase(entries, proscenia::RuntimeInitLoadType::BeforeSceneLoad);
        PROSCENIA_EXPECT(before.has_value() && before.value() == 0u);
        auto after =
            runtime.dispatch_runtime_init_phase(entries, proscenia::RuntimeInitLoadType::AfterSceneLoad);
        PROSCENIA_EXPECT(after.has_value() && after.value() == 1u);
        PROSCENIA_EXPECT(calls == 1);

        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.unity_object_bridge_registers_icalls", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                      PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        const auto test_storage_root =
            std::filesystem::temp_directory_path() / "proscenia_test_app_paths";
        const auto test_persist = (test_storage_root / "persistent").string();
        const auto test_cache = (test_storage_root / "cache").string();
        const auto test_log = (test_storage_root / "logs" / "Player.log").string();
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        bridge.set_app_identity("ProsceniaTestCo", "PathTestApp", "1.2.3");
        bridge.set_storage_dirs(test_persist, test_cache, test_log);
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, PROSCENIA_VM_HANDLE_NULL).has_value());

        const auto defaults = proscenia::UnityObjectBridge::resolve_default_storage_paths(
            "Test/Co:Inc", "My*Game", "/tmp/MyGame_Data");
        PROSCENIA_EXPECT(!defaults.persistent_dir.empty());
        PROSCENIA_EXPECT(!defaults.cache_dir.empty());
        PROSCENIA_EXPECT(!defaults.console_log_path.empty());
        PROSCENIA_EXPECT(defaults.persistent_dir.find('\\') == std::string::npos);
        PROSCENIA_EXPECT(defaults.persistent_dir.find("Test_Co_Inc") != std::string::npos ||
                         defaults.persistent_dir.find("persistent") != std::string::npos);
        PROSCENIA_EXPECT(defaults.persistent_dir.find("My_Game") != std::string::npos ||
                         defaults.persistent_dir.find("Documents") != std::string::npos ||
                         defaults.persistent_dir.find("persistent") != std::string::npos);
        PROSCENIA_EXPECT(defaults.console_log_path.find("Player.log") != std::string::npos);

        // Verify Object::GetOffsetOfInstanceIDInCPlusPlusObject matches NativeAssetObject layout.
        proscenia_value_t off_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Object::GetOffsetOfInstanceIDInCPlusPlusObject", 0,
                          nullptr, &off_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(off_res.kind == PROSCENIA_VAL_I32 && off_res.as.i32 == 8);

        proscenia_value_t main_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Object::CurrentThreadIsMainThread", 0, nullptr,
                          &main_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(main_res.kind == PROSCENIA_VAL_BOOL && main_res.as.b == 1);

        // Missing resource must return null object cleanly.
        proscenia_value_t path_arg{};
        path_arg.kind = PROSCENIA_VAL_UTF8_VIEW;
        path_arg.as.utf8 = {"missing/asset", 13};
        proscenia_value_t load_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.ResourcesAPIInternal::Load", 1,
                                                 &path_arg, &load_res,
                                                 nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(load_res.kind == PROSCENIA_VAL_OBJECT &&
                      load_res.as.obj == PROSCENIA_VM_HANDLE_NULL);

        // Verify Unity 6 graphics/format/allocator/path icall contracts.
        proscenia_value_t cs_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.QualitySettings::get_activeColorSpace", 0, nullptr,
                          &cs_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(cs_res.kind == PROSCENIA_VAL_I32 && cs_res.as.i32 == 0);

        proscenia_value_t gf_args[2]{};
        gf_args[0].kind = PROSCENIA_VAL_I32;
        gf_args[0].as.i32 = 0; // ARGB32
        gf_args[1].kind = PROSCENIA_VAL_BOOL;
        gf_args[1].as.b = 0;
        proscenia_value_t gf_res{};
        PROSCENIA_EXPECT(
            host->vtable->invoke_icall(
                host,
                "UnityEngine.Experimental.Rendering.GraphicsFormatUtility::"
                "GetGraphicsFormat_Native_RenderTextureFormat",
                2, gf_args, &gf_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(gf_res.kind == PROSCENIA_VAL_I32 && gf_res.as.i32 == 8); // R8G8B8A8_UNorm

        proscenia_value_t depth_arg{};
        depth_arg.kind = PROSCENIA_VAL_I32;
        depth_arg.as.i32 = 24;
        proscenia_value_t depth_res{};
        PROSCENIA_EXPECT(
            host->vtable->invoke_icall(
                host,
                "UnityEngine.Experimental.Rendering.GraphicsFormatUtility::"
                "GetDepthStencilFormatFromBitsLegacy_Native",
                1, &depth_arg, &depth_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(depth_res.kind == PROSCENIA_VAL_I32 && depth_res.as.i32 == 93);

        proscenia_value_t srgb_arg{};
        srgb_arg.kind = PROSCENIA_VAL_I32;
        srgb_arg.as.i32 = 4;
        proscenia_value_t srgb_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host,
                          "UnityEngine.Experimental.Rendering.GraphicsFormatUtility::IsSRGBFormat",
                          1, &srgb_arg, &srgb_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(srgb_res.kind == PROSCENIA_VAL_BOOL && srgb_res.as.b == 1);

        struct SpanOut {
            const void* begin = nullptr;
            int32_t length = 0;
        } span{};
        auto span_to_ascii = [](const SpanOut& sp) {
            std::string out;
            const auto* u16 = static_cast<const char16_t*>(sp.begin);
            if (!u16 || sp.length <= 0) return out;
            out.reserve(static_cast<size_t>(sp.length));
            for (int32_t i = 0; i < sp.length; ++i) out.push_back(static_cast<char>(u16[i]));
            return out;
        };
        proscenia_value_t span_arg{};
        span_arg.kind = PROSCENIA_VAL_PTR;
        span_arg.as.ptr = &span;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Application::get_persistentDataPath_Injected", 1,
                          &span_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(span.begin != nullptr && span.length > 0);
        PROSCENIA_EXPECT(span_to_ascii(span) == bridge.persistent_data_path_utf8());
        span = {};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Application::get_temporaryCachePath_Injected", 1,
                          &span_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(span_to_ascii(span) == bridge.temporary_cache_path_utf8());
        span = {};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Application::get_consoleLogPath_Injected", 1,
                          &span_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(span_to_ascii(span) == bridge.console_log_path_utf8());
        span = {};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Application::get_companyName_Injected", 1,
                          &span_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(span_to_ascii(span) == "ProsceniaTestCo");
        span = {};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Application::get_productName_Injected", 1,
                          &span_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(span_to_ascii(span) == "PathTestApp");
        span = {};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Application::get_version_Injected", 1,
                          &span_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(span_to_ascii(span) == "1.2.3");
        std::error_code rm_ec;
        std::filesystem::remove_all(test_storage_root, rm_ec);

        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Bindings.BindingsAllocator::Free", 1, &span_arg,
                          nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        // Verify DownloadHandlerAssetBundle creation, flags, and missing-file handling.
        const char* missing_ab_url = "file:///tmp/proscenia_nonexistent_bundle.ab";
        proscenia_value_t dh_create_args[3]{};
        dh_create_args[0].kind = PROSCENIA_VAL_OBJECT;
        dh_create_args[0].as.obj = PROSCENIA_VM_HANDLE_NULL;
        dh_create_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        dh_create_args[1].as.utf8 = {missing_ab_url, std::strlen(missing_ab_url)};
        dh_create_args[2].kind = PROSCENIA_VAL_U32;
        dh_create_args[2].as.u32 = 0u;
        proscenia_value_t dh_ptr{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Networking.DownloadHandlerAssetBundle::Create", 3,
                          dh_create_args, &dh_ptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(dh_ptr.kind == PROSCENIA_VAL_PTR && dh_ptr.as.ptr != nullptr);

        proscenia_value_t dh_cached_ptr{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Networking.DownloadHandlerAssetBundle::CreateCached",
                          3, dh_create_args, &dh_cached_ptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(dh_cached_ptr.kind == PROSCENIA_VAL_PTR &&
                         dh_cached_ptr.as.ptr != nullptr);

        proscenia_value_t auto_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host,
                          "UnityEngine.Networking.DownloadHandlerAssetBundle::"
                          "get_autoLoadAssetBundle",
                          1, &dh_ptr, &auto_val, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(auto_val.kind == PROSCENIA_VAL_BOOL && auto_val.as.b == 0);

        proscenia_value_t set_auto_args[2]{dh_ptr, {}};
        set_auto_args[1].kind = PROSCENIA_VAL_BOOL;
        set_auto_args[1].as.b = 1;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host,
                          "UnityEngine.Networking.DownloadHandlerAssetBundle::"
                          "set_autoLoadAssetBundle",
                          2, set_auto_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host,
                          "UnityEngine.Networking.DownloadHandlerAssetBundle::"
                          "get_autoLoadAssetBundle",
                          1, &dh_ptr, &auto_val, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(auto_val.kind == PROSCENIA_VAL_BOOL && auto_val.as.b == 1);

        proscenia_value_t complete_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host,
                          "UnityEngine.Networking.DownloadHandlerAssetBundle::"
                          "get_isDownloadComplete",
                          1, &dh_ptr, &complete_val, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(complete_val.kind == PROSCENIA_VAL_BOOL && complete_val.as.b == 0);

        proscenia_value_t uwr_ptr{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Networking.UnityWebRequest::Create", 0, nullptr,
                          &uwr_ptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(uwr_ptr.kind == PROSCENIA_VAL_PTR && uwr_ptr.as.ptr != nullptr);
        proscenia_value_t set_dh_args[2]{uwr_ptr, dh_ptr};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Networking.UnityWebRequest::SetDownloadHandler", 2,
                          set_dh_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Networking.UnityWebRequest::BeginWebRequest", 1,
                          &uwr_ptr, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_value_t uwr_code{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Networking.UnityWebRequest::GetResponseCode", 1,
                          &uwr_ptr, &uwr_code, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(uwr_code.kind == PROSCENIA_VAL_I64 && uwr_code.as.i64 == 404);
        proscenia_value_t uwr_ab{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Networking.DownloadHandlerAssetBundle::get_assetBundle",
                          1, &dh_ptr, &uwr_ab, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(uwr_ab.kind == PROSCENIA_VAL_OBJECT &&
                         uwr_ab.as.obj == PROSCENIA_VM_HANDLE_NULL);

        // Verify AssetBundle LoadAssetWithSubAssets*/LoadAllAssets* icalls are registered.
        proscenia_value_t sub_args[3]{};
        sub_args[0].kind = PROSCENIA_VAL_OBJECT;
        sub_args[0].as.obj = PROSCENIA_VM_HANDLE_NULL;
        sub_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        sub_args[1].as.utf8 = {"", 0};
        sub_args[2].kind = PROSCENIA_VAL_OBJECT;
        sub_args[2].as.obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_value_t sub_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.AssetBundle::LoadAssetWithSubAssetsAsync_Internal", 3,
                          sub_args, &sub_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(sub_res.kind == PROSCENIA_VAL_OBJECT &&
                         sub_res.as.obj == PROSCENIA_VM_HANDLE_NULL);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.AssetBundle::LoadAllAssets_Internal", 2,
                          sub_args + 1, &sub_res, nullptr) == PROSCENIA_SCRIPT_OK);

        // Verify Display dimension icalls used by EventSystem / PhysicsRaycaster.
        proscenia_value_t disp_w{}, disp_h{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Display::get_renderingWidth",
                                                 0, nullptr, &disp_w,
                                                 nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Display::get_renderingHeight", 0, nullptr, &disp_h,
                          nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(disp_w.kind == PROSCENIA_VAL_I32 && disp_w.as.i32 == 1280);
        PROSCENIA_EXPECT(disp_h.kind == PROSCENIA_VAL_I32 && disp_h.as.i32 == 720);

        proscenia_value_t preload_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioClip::get_preloadAudioData",
                                                 0, nullptr, &preload_val,
                                                 nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(preload_val.kind == PROSCENIA_VAL_BOOL && preload_val.as.b == 1);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.AudioSource::GetOutputDataHelper", 0, nullptr, nullptr,
                          nullptr) == PROSCENIA_SCRIPT_OK);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.reflection_fields_and_object_array_contract", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                      PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_h = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "SyntheticAsm", nullptr, 0, &asm_h,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_cfg = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_h, "Demo", "Cfg", &cls_cfg) ==
                      PROSCENIA_SCRIPT_OK);

        uint32_t fid_name = 0, fid_flag = 0, fid_count = 0, fid_tags = 0, fid_gain = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_field(host, cls_cfg, "name", PROSCENIA_FIELD_STRING,
                                                 PROSCENIA_FIELD_UNSUPPORTED, 0u,
                                                 &fid_name) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_field(host, cls_cfg, "enabled", PROSCENIA_FIELD_BOOL,
                                                 PROSCENIA_FIELD_UNSUPPORTED, 1u,
                                                 &fid_flag) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_field(host, cls_cfg, "count", PROSCENIA_FIELD_I32,
                                                 PROSCENIA_FIELD_UNSUPPORTED, 4u,
                                                 &fid_count) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_field(host, cls_cfg, "gain", PROSCENIA_FIELD_F32,
                                                 PROSCENIA_FIELD_UNSUPPORTED, 4u,
                                                 &fid_gain) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_field(host, cls_cfg, "tags", PROSCENIA_FIELD_ARRAY,
                                                 PROSCENIA_FIELD_STRING, 0u,
                                                 &fid_tags) == PROSCENIA_SCRIPT_OK);

        proscenia_vm_object_t obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_cfg, &obj, nullptr) ==
                      PROSCENIA_SCRIPT_OK);

        proscenia_vm_class_t queried_cls = 0;
        PROSCENIA_EXPECT(host->vtable->get_object_class(host, obj, &queried_cls) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(queried_cls == cls_cfg);

        int32_t is_inst = 0;
        PROSCENIA_EXPECT(host->vtable->is_instance_of_type(host, obj, cls_cfg, &is_inst) ==
                      PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(is_inst == 1);
        PROSCENIA_EXPECT(host->vtable->is_instance_of_type(host, obj, cls_cfg + 99u, &is_inst) ==
                      PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(is_inst == 0);

        proscenia_vm_object_t arr_items[2]{obj, obj};
        proscenia_vm_object_t arr_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object_array(host, cls_cfg, arr_items, 2u, &arr_obj,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
        size_t arr_len = 0;
        PROSCENIA_EXPECT(proscenia_mock_get_array_length(host, arr_obj, &arr_len) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(arr_len == 2u);

        // Drive UnityObjectBridge's JsonUtility::FromJsonInternal through the pure C11 ABI.
        const auto test_storage_root =
            std::filesystem::temp_directory_path() / "proscenia_test_app_paths";
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        bridge.set_storage_dirs((test_storage_root / "persistent").string(),
                                (test_storage_root / "cache").string(),
                                (test_storage_root / "logs" / "Player.log").string());
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, PROSCENIA_VM_HANDLE_NULL).has_value());
        std::error_code rm_ec;
        std::filesystem::remove_all(test_storage_root, rm_ec);

        const char* json =
            R"({"name":"proscenia","enabled":true,"count":42,"gain":1.5,"tags":["a","b","c"]})";
        proscenia_value_t jargs[3]{};
        jargs[0].kind = PROSCENIA_VAL_UTF8_VIEW;
        jargs[0].as.utf8 = {json, std::strlen(json)};
        jargs[1].kind = PROSCENIA_VAL_OBJECT;
        jargs[1].as.obj = obj;
        jargs[2].kind = PROSCENIA_VAL_OBJECT;
        jargs[2].as.obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_value_t jres{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.JsonUtility::FromJsonInternal",
                                                 3u, jargs, &jres, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(jres.kind == PROSCENIA_VAL_OBJECT && jres.as.obj == obj);

        char name_buf[32] = {};
        size_t got = 0;
        PROSCENIA_EXPECT(proscenia_mock_get_field_bytes(host, obj, fid_name, name_buf, sizeof(name_buf),
                                                  &got) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::string(name_buf, got) == "proscenia");

        uint8_t flag_val = 0;
        PROSCENIA_EXPECT(proscenia_mock_get_field_bytes(host, obj, fid_flag, &flag_val, sizeof(flag_val),
                                                  &got) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(got == 1u && flag_val == 1u);

        int32_t count_val = 0;
        PROSCENIA_EXPECT(proscenia_mock_get_field_bytes(host, obj, fid_count, &count_val,
                                                  sizeof(count_val), &got) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(got == 4u && count_val == 42);

        float gain_val = 0.0f;
        PROSCENIA_EXPECT(proscenia_mock_get_field_bytes(host, obj, fid_gain, &gain_val, sizeof(gain_val),
                                                  &got) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(got == 4u);
        PROSCENIA_EXPECT_NEAR(gain_val, 1.5f, 1e-5f);

        size_t tag_count = 0;
        PROSCENIA_EXPECT(proscenia_mock_get_field_list_count(host, obj, fid_tags, &tag_count) ==
                      PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(tag_count == 3u);

        // Directly verify set_field_list_or_array for List<T> contract as well.
        proscenia_value_t list_elems[2]{};
        list_elems[0].kind = PROSCENIA_VAL_I32;
        list_elems[0].as.i32 = 7;
        list_elems[1].kind = PROSCENIA_VAL_I32;
        list_elems[1].as.i32 = 11;
        PROSCENIA_EXPECT(host->vtable->set_field_list_or_array(
                          host, obj, fid_tags, PROSCENIA_FIELD_LIST, PROSCENIA_VM_HANDLE_NULL,
                          PROSCENIA_FIELD_I32, list_elems, 2u) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_get_field_list_count(host, obj, fid_tags, &tag_count) ==
                      PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(tag_count == 2u);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.audio_source_add_component_and_clock", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_audio = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.AudioModule", nullptr,
                                                           0, &asm_audio,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_assembly_t asm_core = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        proscenia_vm_class_t cls_tr = 0;
        proscenia_vm_class_t cls_clip = 0;
        proscenia_vm_class_t cls_src = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_audio, "UnityEngine", "AudioClip",
                                                       &cls_clip) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_audio, "UnityEngine",
                                                       "AudioSource",
                                                       &cls_src) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_method_t m_sb = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_src, "get_spatialBlend", 0,
                             [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t*, void*) {
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_sb) == PROSCENIA_SCRIPT_OK);

        // Provide m_CachedPtr and create_object_from_type hooks for the mock backend so
        // AddComponent<AudioSource> and AudioSource/AudioClip icalls run end-to-end.
        static std::unordered_map<proscenia_vm_object_t, void*> s_cached_ptrs;
        static proscenia_vm_class_t s_src_cls = 0;
        static proscenia_vm_class_t s_clip_cls = 0;
        s_cached_ptrs.clear();
        s_src_cls = cls_src;
        s_clip_cls = cls_clip;
        const auto* orig_vt = host->vtable;
        proscenia_script_host_vtable_t vt_copy = *orig_vt;
        vt_copy.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                   const char* name, void* ptr) {
            if (name && std::strcmp(name, "m_CachedPtr") == 0) s_cached_ptrs[obj] = ptr;
            return PROSCENIA_SCRIPT_OK;
        };
        vt_copy.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                   const char* name, void** out_ptr) {
            if (!out_ptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            *out_ptr = nullptr;
            if (name && std::strcmp(name, "m_CachedPtr") == 0) {
                if (auto it = s_cached_ptrs.find(obj); it != s_cached_ptrs.end()) {
                    *out_ptr = it->second;
                }
            }
            return PROSCENIA_SCRIPT_OK;
        };
        vt_copy.create_object_from_type = [](proscenia_script_host_t* h,
                                             proscenia_vm_object_t type_obj,
                                             proscenia_vm_object_t* out_obj,
                                             proscenia_error_buf_t* err) {
            return h->vtable->create_object(h, (type_obj == 2u) ? s_clip_cls : s_src_cls, out_obj,
                                            err);
        };
        host->vtable = &vt_copy;

        const auto test_storage_root =
            std::filesystem::temp_directory_path() / "proscenia_test_app_paths";
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        bridge.set_storage_dirs((test_storage_root / "persistent").string(),
                                (test_storage_root / "cache").string(),
                                (test_storage_root / "logs" / "Player.log").string());
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
        std::error_code rm_ec;
        std::filesystem::remove_all(test_storage_root, rm_ec);

        proscenia_vm_object_t go_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t go_args[2]{};
        go_args[0].kind = PROSCENIA_VAL_OBJECT;
        go_args[0].as.obj = go_obj;
        go_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        go_args[1].as.utf8 = {"VoiceNode", 9};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, go_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        proscenia_value_t add_args[2]{};
        add_args[0].kind = PROSCENIA_VAL_OBJECT;
        add_args[0].as.obj = go_obj;
        add_args[1].kind = PROSCENIA_VAL_OBJECT;
        add_args[1].as.obj = 1u; // AudioSource
        proscenia_value_t src_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             add_args, &src_val, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(src_val.kind == PROSCENIA_VAL_OBJECT &&
                         src_val.as.obj != PROSCENIA_VM_HANDLE_NULL);

        // Verify AddComponent classified AudioSource as class_id == 82 (not MonoBehaviour 114).
        bool found_audio_source = false;
        for (const auto& up : bridge.objects()) {
            if (up && up->class_id == 82) {
                found_audio_source = true;
                break;
            }
        }
        PROSCENIA_EXPECT(found_audio_source);

        // Create a native AudioClip object and initialize it as a 0.5s clip (22050 @ 44100 Hz).
        add_args[1].as.obj = 2u; // AudioClip
        proscenia_value_t clip_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             add_args, &clip_val, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(clip_val.kind == PROSCENIA_VAL_OBJECT &&
                         clip_val.as.obj != PROSCENIA_VM_HANDLE_NULL);
        proscenia_value_t init_clip[6]{};
        init_clip[0] = clip_val;
        init_clip[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        init_clip[1].as.utf8 = {"se_test", 7};
        init_clip[2].kind = PROSCENIA_VAL_I32;
        init_clip[2].as.i32 = 22050;
        init_clip[3].kind = PROSCENIA_VAL_I32;
        init_clip[3].as.i32 = 2;
        init_clip[4].kind = PROSCENIA_VAL_I32;
        init_clip[4].as.i32 = 44100;
        init_clip[5].kind = PROSCENIA_VAL_BOOL;
        init_clip[5].as.b = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioClip::CreateUserSound", 6, init_clip, nullptr,
                             nullptr) == PROSCENIA_SCRIPT_OK);

        proscenia_value_t set_clip_args[2]{src_val, clip_val};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::set_clip", 2,
                                                    set_clip_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);

        // UnPause on a stopped source must not start playback.
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::UnPause", 1,
                                                    &src_val, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_value_t playing{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_isPlaying",
                                                    1, &src_val, &playing,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(playing.as.b == 0);

        // Play -> advance 0.3s -> Pause -> advance 0.5s (frozen) -> UnPause -> advance 0.25s -> done.
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::Play", 1,
                                                    &src_val, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        bridge.tick_coroutines(host, 0.3f);
        proscenia_value_t tval{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_isPlaying",
                                                    1, &src_val, &playing,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_time", 1,
                                                    &src_val, &tval,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(playing.as.b == 1);
        PROSCENIA_EXPECT_NEAR(tval.as.f32, 0.3f, 1e-4f);

        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::Pause", 1,
                                                    &src_val, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        bridge.tick_coroutines(host, 0.5f);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_isPlaying",
                                                    1, &src_val, &playing,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_time", 1,
                                                    &src_val, &tval,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(playing.as.b == 0);
        PROSCENIA_EXPECT_NEAR(tval.as.f32, 0.3f, 1e-4f);

        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::UnPause", 1,
                                                    &src_val, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        bridge.tick_coroutines(host, 0.25f);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_isPlaying",
                                                    1, &src_val, &playing,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_time", 1,
                                                    &src_val, &tval,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(playing.as.b == 0);
        PROSCENIA_EXPECT_NEAR(tval.as.f32, 0.0f, 1e-4f);

        // Looping clip wraps time instead of stopping.
        proscenia_value_t loop_args[2]{src_val, {}};
        loop_args[1].kind = PROSCENIA_VAL_BOOL;
        loop_args[1].as.b = 1;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::set_loop", 2,
                                                    loop_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::Play", 1,
                                                    &src_val, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        bridge.tick_coroutines(host, 0.65f);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_isPlaying",
                                                    1, &src_val, &playing,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_time", 1,
                                                    &src_val, &tval,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(playing.as.b == 1);
        PROSCENIA_EXPECT_NEAR(tval.as.f32, 0.15f, 1e-4f);

        // Zero-length non-streaming non-looping clip terminates instead of hanging.
        loop_args[1].as.b = 0;
        init_clip[2].as.i32 = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioClip::CreateUserSound", 6, init_clip, nullptr,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::set_loop", 2,
                                                    loop_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::Stop", 1,
                                                    &src_val, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::Play", 1,
                                                    &src_val, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        bridge.tick_coroutines(host, 0.06f);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::get_isPlaying",
                                                    1, &src_val, &playing,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(playing.as.b == 0);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.coroutine_transform_destroy_and_send_message", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_core = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        proscenia_vm_class_t cls_tr = 0;
        proscenia_vm_class_t cls_co = 0;
        proscenia_vm_class_t cls_mb = 0;
        proscenia_vm_class_t cls_en = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Coroutine",
                                                       &cls_co) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "Game", "TestBehaviour",
                                                       &cls_mb) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "Game", "TestEnum",
                                                       &cls_en) == PROSCENIA_SCRIPT_OK);

        struct MockState {
            std::unordered_map<proscenia_vm_object_t, void*> cached_ptrs;
            proscenia_vm_class_t cls_en = 0;
            proscenia_vm_class_t cls_mb = 0;
            proscenia_vm_object_t start_enum_obj = 0;
            proscenia_vm_object_t named_enum_obj = 0;
            int start_ticks = 0;
            int named_ticks = 0;
            int send_msg_calls = 0;
            int on_disable_calls = 0;
            int on_destroy_calls = 0;
        };
        static MockState s_st;
        s_st = MockState{};
        s_st.cls_en = cls_en;
        s_st.cls_mb = cls_mb;

        proscenia_vm_method_t m_tmp = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_en, "MoveNext", 0,
                             [](proscenia_script_host_t*, proscenia_vm_object_t self, uint32_t,
                                const proscenia_value_t*, proscenia_value_t* out, void*) {
                                 if (self == s_st.start_enum_obj) {
                                     ++s_st.start_ticks;
                                     out->kind = PROSCENIA_VAL_BOOL;
                                     out->as.b = (s_st.start_ticks < 3) ? 1u : 0u;
                                 } else if (self == s_st.named_enum_obj) {
                                     ++s_st.named_ticks;
                                     out->kind = PROSCENIA_VAL_BOOL;
                                     out->as.b = 1u;
                                 }
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_mb, "Start", 0,
                             [](proscenia_script_host_t* h, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t* out, void*) {
                                 proscenia_vm_object_t eo = 0;
                                 (void)h->vtable->create_object(h, s_st.cls_en, &eo, nullptr);
                                 s_st.start_enum_obj = eo;
                                 out->kind = PROSCENIA_VAL_OBJECT;
                                 out->as.obj = eo;
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_mb, "RunNamed", 0,
                             [](proscenia_script_host_t* h, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t* out, void*) {
                                 proscenia_vm_object_t eo = 0;
                                 (void)h->vtable->create_object(h, s_st.cls_en, &eo, nullptr);
                                 s_st.named_enum_obj = eo;
                                 out->kind = PROSCENIA_VAL_OBJECT;
                                 out->as.obj = eo;
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_mb, "Ping", 0,
                             [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t*, void*) {
                                 ++s_st.send_msg_calls;
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_mb, "OnDisable", 0,
                             [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t*, void*) {
                                 ++s_st.on_disable_calls;
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_mb, "OnDestroy", 0,
                             [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t*, void*) {
                                 ++s_st.on_destroy_calls;
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);

        const auto* orig_vt = host->vtable;
        proscenia_script_host_vtable_t vt_copy = *orig_vt;
        vt_copy.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                   const char* name, void* ptr) {
            if (name && std::strcmp(name, "m_CachedPtr") == 0) s_st.cached_ptrs[obj] = ptr;
            return PROSCENIA_SCRIPT_OK;
        };
        vt_copy.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                   const char* name, void** out_ptr) {
            if (!out_ptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            *out_ptr = nullptr;
            if (name && std::strcmp(name, "m_CachedPtr") == 0) {
                if (auto it = s_st.cached_ptrs.find(obj); it != s_st.cached_ptrs.end()) {
                    *out_ptr = it->second;
                }
            }
            return PROSCENIA_SCRIPT_OK;
        };
        vt_copy.create_object_from_type = [](proscenia_script_host_t* h,
                                             proscenia_vm_object_t /*type_obj*/,
                                             proscenia_vm_object_t* out_obj,
                                             proscenia_error_buf_t* err) {
            return h->vtable->create_object(h, s_st.cls_mb, out_obj, err);
        };
        host->vtable = &vt_copy;

        const auto test_storage_root =
            std::filesystem::temp_directory_path() / "proscenia_test_app_paths";
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        bridge.set_storage_dirs((test_storage_root / "persistent").string(),
                                (test_storage_root / "cache").string(),
                                (test_storage_root / "logs" / "Player.log").string());
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
        std::error_code rm_ec;
        std::filesystem::remove_all(test_storage_root, rm_ec);

        proscenia_vm_object_t go_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t go_args[2]{};
        go_args[0].kind = PROSCENIA_VAL_OBJECT;
        go_args[0].as.obj = go_obj;
        go_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        go_args[1].as.utf8 = {"TestGO", 6};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, go_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_value_t add_args[2]{};
        add_args[0].kind = PROSCENIA_VAL_OBJECT;
        add_args[0].as.obj = go_obj;
        add_args[1].kind = PROSCENIA_VAL_OBJECT;
        add_args[1].as.obj = 1u;
        proscenia_value_t mb_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             add_args, &mb_val, nullptr) == PROSCENIA_SCRIPT_OK);
        const proscenia_vm_object_t mb_obj = mb_val.as.obj;

        proscenia::NativeAssetObject* go_nat = nullptr;
        proscenia::NativeAssetObject* tr_nat = nullptr;
        proscenia::NativeAssetObject* mb_nat = nullptr;
        for (const auto& up : bridge.objects()) {
            if (!up) continue;
            if (up->class_id == 1) go_nat = up.get();
            else if (up->class_id == 4) tr_nat = up.get();
            else if (up->class_id == 114) mb_nat = up.get();
        }
        PROSCENIA_EXPECT(go_nat != nullptr && tr_nat != nullptr && mb_nat != nullptr);
        mb_nat->enabled = true;

        // 1. IEnumerator Start() auto-starts as a coroutine and ticks across frames.
        bridge.awaken_instantiated_behaviours(host);
        PROSCENIA_EXPECT(s_st.start_ticks == 1);
        bridge.tick_coroutines(host, 0.016f);
        PROSCENIA_EXPECT(s_st.start_ticks == 2);
        bridge.tick_coroutines(host, 0.016f);
        PROSCENIA_EXPECT(s_st.start_ticks == 3);
        bridge.tick_coroutines(host, 0.016f);
        PROSCENIA_EXPECT(s_st.start_ticks == 3);

        // 2. StartCoroutineManaged (string) + StopCoroutine (string) via ManagedSpanWrapper.
        struct Span {
            void* begin;
            int32_t length;
        };
        const std::u16string rn_u16 = u"RunNamed";
        Span rn_span{const_cast<char16_t*>(rn_u16.data()), static_cast<int32_t>(rn_u16.size())};
        proscenia_value_t sc_args[2]{};
        sc_args[0].kind = PROSCENIA_VAL_OBJECT;
        sc_args[0].as.obj = mb_obj;
        sc_args[1].kind = PROSCENIA_VAL_PTR;
        sc_args[1].as.ptr = &rn_span;
        proscenia_value_t co_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.MonoBehaviour::StartCoroutineManaged_Injected", 2,
                             sc_args, &co_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(s_st.named_ticks == 1);
        bridge.tick_coroutines(host, 0.016f);
        PROSCENIA_EXPECT(s_st.named_ticks == 2);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.MonoBehaviour::StopCoroutine_Injected", 2, sc_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        bridge.tick_coroutines(host, 0.016f);
        PROSCENIA_EXPECT(s_st.named_ticks == 2);

        // 3. Component::SendMessage_Injected delivers ManagedSpanWrapper even when disabled.
        mb_nat->enabled = false;
        const std::u16string ping_u16 = u"Ping";
        Span ping_span{const_cast<char16_t*>(ping_u16.data()),
                       static_cast<int32_t>(ping_u16.size())};
        proscenia_value_t sm_args[2]{};
        sm_args[0].kind = PROSCENIA_VAL_OBJECT;
        sm_args[0].as.obj = mb_obj;
        sm_args[1].kind = PROSCENIA_VAL_PTR;
        sm_args[1].as.ptr = &ping_span;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Component::SendMessage_Injected", 2, sm_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(s_st.send_msg_calls == 1);

        // 4. TransformDirection ignores scale; TransformVector applies scale & rotation; inverses recover input.
        const float half = 0.78539816f; // 45 deg -> 90 deg rotation around Y
        tr_nat->local_rotation = {0.0f, std::sin(half), 0.0f, std::cos(half)};
        tr_nat->local_scale = {2.0f, 3.0f, 4.0f};
        proscenia::Vec3 in_v{1.0f, 0.0f, 0.0f};
        proscenia::Vec3 out_v{};
        proscenia::Vec3 round_v{};
        proscenia_value_t td_args[3]{};
        td_args[0].kind = PROSCENIA_VAL_PTR;
        td_args[0].as.ptr = tr_nat;
        td_args[1].kind = PROSCENIA_VAL_PTR;
        td_args[1].as.ptr = &in_v;
        td_args[2].kind = PROSCENIA_VAL_PTR;
        td_args[2].as.ptr = &out_v;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::TransformDirection_Injected", 3,
                             td_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(out_v.x, 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(out_v.y, 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(out_v.z, -1.0f, 1e-4f);
        td_args[1].as.ptr = &out_v;
        td_args[2].as.ptr = &round_v;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::InverseTransformDirection_Injected", 3,
                             td_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(round_v.x, 1.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(round_v.z, 0.0f, 1e-4f);

        td_args[1].as.ptr = &in_v;
        td_args[2].as.ptr = &out_v;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::TransformVector_Injected", 3, td_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(out_v.x, 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(out_v.z, -2.0f, 1e-4f);
        td_args[1].as.ptr = &out_v;
        td_args[2].as.ptr = &round_v;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::InverseTransformVector_Injected", 3,
                             td_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(round_v.x, 1.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(round_v.z, 0.0f, 1e-4f);

        // 5. Object::Destroy defers component teardown and zeroes m_CachedPtr.
        mb_nat->on_enable_called = true;
        proscenia_value_t d_args[2]{};
        d_args[0].kind = PROSCENIA_VAL_OBJECT;
        d_args[0].as.obj = mb_obj;
        d_args[1].kind = PROSCENIA_VAL_F32;
        d_args[1].as.f32 = 0.0f;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Object::Destroy", 2, d_args,
                                                    nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(!mb_nat->destroyed);
        PROSCENIA_EXPECT(s_st.cached_ptrs[mb_obj] != nullptr);
        bridge.tick_coroutines(host, 0.016f);
        PROSCENIA_EXPECT(mb_nat->destroyed);
        PROSCENIA_EXPECT(s_st.on_disable_calls == 1);
        PROSCENIA_EXPECT(s_st.on_destroy_calls == 1);
        PROSCENIA_EXPECT(s_st.cached_ptrs[mb_obj] == nullptr);
        PROSCENIA_EXPECT(go_nat->components.size() == 1u);

        // DestroyImmediate runs synchronously on a second component.
        proscenia_value_t mb2_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             add_args, &mb2_val, nullptr) == PROSCENIA_SCRIPT_OK);
        const proscenia_vm_object_t mb2_obj = mb2_val.as.obj;
        proscenia::NativeAssetObject* mb2_nat = nullptr;
        for (const auto& up : bridge.objects()) {
            if (up && up->class_id == 114 && up.get() != mb_nat) mb2_nat = up.get();
        }
        PROSCENIA_EXPECT(mb2_nat != nullptr);
        mb2_nat->on_enable_called = true;
        proscenia_value_t di_arg{};
        di_arg.kind = PROSCENIA_VAL_OBJECT;
        di_arg.as.obj = mb2_obj;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Object::DestroyImmediate", 1,
                                                    &di_arg, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(mb2_nat->destroyed);
        PROSCENIA_EXPECT(s_st.on_disable_calls == 2);
        PROSCENIA_EXPECT(s_st.on_destroy_calls == 2);
        PROSCENIA_EXPECT(s_st.cached_ptrs[mb2_obj] == nullptr);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.audio_sample_and_prefab_clone_and_animator", [] {
        const auto* desc = proscenia_mock_backend_descriptor();
        PROSCENIA_EXPECT(desc != nullptr);
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(desc->create_host(&host, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        proscenia::RuntimeConfig cfg{};
        cfg.forbid_jit = true;
        PROSCENIA_EXPECT(static_cast<bool>(runtime.initialize(cfg)));

        proscenia_vm_assembly_t asm_core = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_assembly_t asm_audio = PROSCENIA_VM_HANDLE_NULL;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.AudioModule", nullptr,
                                                           0, &asm_audio,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0, cls_tr = 0, cls_src = 0, cls_clip = 0, cls_anim = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_audio, "UnityEngine", "AudioSource",
                                                       &cls_src) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_audio, "UnityEngine", "AudioClip",
                                                       &cls_clip) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Animator",
                                                       &cls_anim) == PROSCENIA_SCRIPT_OK);

        struct MockAudioState {
            std::unordered_map<proscenia_vm_object_t, void*> cached_ptrs;
            std::unordered_map<proscenia_vm_object_t, std::vector<float>> arrays;
            proscenia_vm_object_t next_arr = 9000;
            proscenia_vm_class_t cls_src = 0;
        };
        static MockAudioState s_ast;
        s_ast = MockAudioState{};
        s_ast.cls_src = cls_src;

        static proscenia_script_host_vtable_t s_vt;
        const proscenia_script_host_vtable_t* orig_vt = host->vtable;
        s_vt = *orig_vt;
        s_vt.create_object_from_type = [](proscenia_script_host_t* h,
                                          proscenia_vm_object_t type_obj,
                                          proscenia_vm_object_t* out_obj,
                                          proscenia_error_buf_t* err) -> proscenia_script_status_t {
            return h->vtable->create_object(h, static_cast<proscenia_vm_class_t>(type_obj), out_obj,
                                            err);
        };
        s_vt.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                const char* name, void* ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0) s_ast.cached_ptrs[obj] = ptr;
            return PROSCENIA_SCRIPT_OK;
        };
        s_vt.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                const char* name, void** out) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0 && out) {
                auto it = s_ast.cached_ptrs.find(obj);
                *out = (it != s_ast.cached_ptrs.end()) ? it->second : nullptr;
            }
            return PROSCENIA_SCRIPT_OK;
        };
        s_vt.get_array_data = [](proscenia_script_host_t*, proscenia_vm_object_t arr,
                                 const void** out_data, size_t* out_len,
                                 size_t* out_es) -> proscenia_script_status_t {
            auto it = s_ast.arrays.find(arr);
            if (it == s_ast.arrays.end()) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            *out_data = it->second.data();
            *out_len = it->second.size();
            *out_es = sizeof(float);
            return PROSCENIA_SCRIPT_OK;
        };
        s_vt.write_array_data = [](proscenia_script_host_t*, proscenia_vm_object_t arr,
                                   size_t elem_off, const void* src,
                                   size_t byte_len) -> proscenia_script_status_t {
            auto it = s_ast.arrays.find(arr);
            if (it == s_ast.arrays.end() || elem_off > it->second.size() ||
                byte_len > (it->second.size() - elem_off) * sizeof(float)) {
                return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            }
            std::memcpy(reinterpret_cast<uint8_t*>(it->second.data()) + elem_off * sizeof(float),
                        src, byte_len);
            return PROSCENIA_SCRIPT_OK;
        };
        host->vtable = &s_vt;

        proscenia_vm_method_t m_sb = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_src, "get_spatialBlend", 0,
                             [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t*, void*) {
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_sb) == PROSCENIA_SCRIPT_OK);

        const auto test_storage_root =
            std::filesystem::temp_directory_path() / "proscenia_test_app_paths";
        proscenia::AssetDatabase assets("/tmp");
        proscenia::UnityObjectBridge bridge;
        bridge.set_storage_dirs((test_storage_root / "persistent").string(),
                                (test_storage_root / "cache").string(),
                                (test_storage_root / "logs" / "Player.log").string());
        PROSCENIA_EXPECT(static_cast<bool>(bridge.register_icalls(host, &assets, asm_core)));
        std::error_code rm_ec;
        std::filesystem::remove_all(test_storage_root, rm_ec);

        // Register a 440 Hz synthetic sine sample reader callback.
        int cb_calls = 0;
        bridge.set_audio_sample_read_callback(
            [&](const proscenia::NativeAssetObject&, uint64_t off, uint32_t cnt, int32_t,
                float* out) -> bool {
                ++cb_calls;
                constexpr double kTwoPi = 6.283185307179586;
                for (uint32_t i = 0; i < cnt; ++i) {
                    const double t = static_cast<double>(off + i) / 44100.0;
                    out[i] = 0.5f * static_cast<float>(std::sin(kTwoPi * 440.0 * t));
                }
                return true;
            });

        // Create GameObject + AudioClip + AudioSource.
        proscenia_vm_object_t go_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t go_arg{};
        go_arg.kind = PROSCENIA_VAL_OBJECT;
        go_arg.as.obj = go_obj;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_CreateGameObject", 1, &go_arg,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::NativeAssetObject* go_nat = nullptr;
        for (const auto& up : bridge.objects()) {
            if (up && up->class_id == 1) go_nat = up.get();
        }
        PROSCENIA_EXPECT(go_nat != nullptr);

        proscenia_value_t clip_add_args[2]{go_arg, {}};
        clip_add_args[1].kind = PROSCENIA_VAL_OBJECT;
        clip_add_args[1].as.obj = cls_clip;
        proscenia_value_t clip_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             clip_add_args, &clip_res, nullptr) == PROSCENIA_SCRIPT_OK);
        const proscenia_vm_object_t clip_obj = clip_res.as.obj;
        PROSCENIA_EXPECT(clip_obj != PROSCENIA_VM_HANDLE_NULL);
        proscenia::NativeAssetObject* clip_nat =
            bridge.find_native_mut(s_ast.cached_ptrs[clip_obj]);
        PROSCENIA_EXPECT(clip_nat != nullptr);
        if (clip_nat) clip_nat->class_id = 83;
        const char* clip_nm = "TestVoice";
        proscenia_value_t init_args[6]{};
        init_args[0].kind = PROSCENIA_VAL_OBJECT;
        init_args[0].as.obj = clip_obj;
        init_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        init_args[1].as.utf8 = {clip_nm, std::strlen(clip_nm)};
        init_args[2].kind = PROSCENIA_VAL_I32;
        init_args[2].as.i32 = 44100;
        init_args[3].kind = PROSCENIA_VAL_I32;
        init_args[3].as.i32 = 1;
        init_args[4].kind = PROSCENIA_VAL_I32;
        init_args[4].as.i32 = 44100;
        init_args[5].kind = PROSCENIA_VAL_BOOL;
        init_args[5].as.b = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioClip::CreateUserSound",
                                                    6, init_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_object_t src_obj = 0;
        proscenia::NativeAssetObject* src_nat = nullptr;
        proscenia_value_t add_args[2]{};
        add_args[0].kind = PROSCENIA_VAL_OBJECT;
        add_args[0].as.obj = go_obj;
        add_args[1].kind = PROSCENIA_VAL_OBJECT;
        add_args[1].as.obj = cls_src;
        proscenia_value_t add_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             add_args, &add_res, nullptr) == PROSCENIA_SCRIPT_OK);
        src_obj = add_res.as.obj;
        PROSCENIA_EXPECT(src_obj != PROSCENIA_VM_HANDLE_NULL);
        for (const auto& up : bridge.objects()) {
            if (up && up->class_id == 82 && up->owner_go == go_nat) src_nat = up.get();
        }
        PROSCENIA_EXPECT(src_nat != nullptr);

        proscenia_value_t sc_args[2]{};
        sc_args[0].kind = PROSCENIA_VAL_PTR;
        sc_args[0].as.ptr = src_nat;
        sc_args[1].kind = PROSCENIA_VAL_PTR;
        sc_args[1].as.ptr = clip_nat;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::set_clip", 2,
                                                    sc_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_value_t play_arg{};
        play_arg.kind = PROSCENIA_VAL_PTR;
        play_arg.as.ptr = src_nat;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::Play", 1,
                                                    &play_arg, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);

        // Managed float[] path via get_array_data + write_array_data (matches Unity 6).
        const proscenia_vm_object_t out_arr = s_ast.next_arr++;
        s_ast.arrays[out_arr].assign(256u, 0.0f);
        proscenia_value_t go_out[3]{};
        go_out[0] = play_arg;
        go_out[1].kind = PROSCENIA_VAL_OBJECT;
        go_out[1].as.obj = out_arr;
        go_out[2].kind = PROSCENIA_VAL_I32;
        go_out[2].as.i32 = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioSource::GetOutputDataHelper", 3, go_out,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        float peak = 0.0f;
        for (float v : s_ast.arrays[out_arr]) peak = std::max(peak, std::fabs(v));
        PROSCENIA_EXPECT(cb_calls == 1);
        PROSCENIA_EXPECT(peak > 0.3f && peak < 0.6f);

        // BlittableArrayWrapper path for GetSpectrumDataHelper -> nonzero FFT peak.
        struct BlittableArr {
            void* data;
            int32_t size;
            int32_t update_flags;
        };
        std::vector<float> spec(256u, 0.0f);
        BlittableArr wrap{spec.data(), 256, 0};
        proscenia_value_t sp_args[3]{};
        sp_args[0] = play_arg;
        sp_args[1].kind = PROSCENIA_VAL_PTR;
        sp_args[1].as.ptr = &wrap;
        sp_args[2].kind = PROSCENIA_VAL_I32;
        sp_args[2].as.i32 = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioSource::GetSpectrumDataHelper", 3, sp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        float max_mag = 0.0f;
        for (float v : spec) max_mag = std::max(max_mag, v);
        PROSCENIA_EXPECT(max_mag > 0.05f);

        // Muted or paused output must return all zeros.
        proscenia_value_t mute_args[2]{play_arg, {}};
        mute_args[1].kind = PROSCENIA_VAL_BOOL;
        mute_args[1].as.b = 1;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioSource::set_mute", 2,
                                                    mute_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioSource::GetOutputDataHelper", 3, go_out,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        float muted_peak = 0.0f;
        for (float v : s_ast.arrays[out_arr]) muted_peak = std::max(muted_peak, std::fabs(v));
        PROSCENIA_EXPECT(muted_peak == 0.0f);

        // AudioClip::SetData / GetData overrides callback PCM cleanly.
        const proscenia_vm_object_t pcm_in = s_ast.next_arr++;
        const proscenia_vm_object_t pcm_out = s_ast.next_arr++;
        s_ast.arrays[pcm_in] = {0.25f, -0.5f, 0.75f, -0.125f};
        s_ast.arrays[pcm_out].assign(4u, 0.0f);
        proscenia_value_t sd_args[3]{};
        sd_args[0].kind = PROSCENIA_VAL_PTR;
        sd_args[0].as.ptr = clip_nat;
        sd_args[1].kind = PROSCENIA_VAL_OBJECT;
        sd_args[1].as.obj = pcm_in;
        sd_args[2].kind = PROSCENIA_VAL_I32;
        sd_args[2].as.i32 = 0;
        proscenia_value_t bres{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioClip::SetData", 3,
                                                    sd_args, &bres, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(bres.as.b == 1);
        sd_args[1].as.obj = pcm_out;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.AudioClip::GetData", 3,
                                                    sd_args, &bres, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(bres.as.b == 1);
        PROSCENIA_EXPECT(std::fabs(s_ast.arrays[pcm_out][0] - 0.25f) < 1e-5f);
        PROSCENIA_EXPECT(std::fabs(s_ast.arrays[pcm_out][1] + 0.5f) < 1e-5f);
        PROSCENIA_EXPECT(std::fabs(s_ast.arrays[pcm_out][2] - 0.75f) < 1e-5f);
        PROSCENIA_EXPECT(std::fabs(s_ast.arrays[pcm_out][3] + 0.125f) < 1e-5f);

        // Prefab template stays intact (is_prefab_template == true, m_CachedPtr preserved)
        // when Internal_CloneSingle is invoked on it.
        go_nat->is_prefab_template = true;
        proscenia_value_t clone_arg{};
        clone_arg.kind = PROSCENIA_VAL_OBJECT;
        clone_arg.as.obj = go_obj;
        proscenia_value_t clone_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Object::Internal_CloneSingle", 1, &clone_arg,
                             &clone_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(go_nat->is_prefab_template);
        PROSCENIA_EXPECT(!go_nat->destroyed);
        PROSCENIA_EXPECT(s_ast.cached_ptrs[go_obj] != nullptr);

        // Verify Animator control icalls are bound and execute cleanly.
        proscenia_value_t anim_obj_args[2]{go_arg, {}};
        anim_obj_args[1].kind = PROSCENIA_VAL_OBJECT;
        anim_obj_args[1].as.obj = cls_anim;
        proscenia_value_t anim_spd_args[2]{};
        anim_spd_args[0].kind = PROSCENIA_VAL_PTR;
        anim_spd_args[0].as.ptr = nullptr;
        anim_spd_args[1].kind = PROSCENIA_VAL_F32;
        anim_spd_args[1].as.f32 = 2.0f;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Animator::set_speed", 2,
                                                    anim_spd_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Animator::CrossFade", 2,
                                                    anim_spd_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Animator::SetBoolString", 2,
                                                    anim_spd_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Animator::SetFloatString", 2,
                                                    anim_spd_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Animator::SetIntegerString",
                                                    2, anim_spd_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Animator::SetTriggerString",
                                                    2, anim_spd_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Animator::ResetTriggerString", 2, anim_spd_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_value_t ref_ppu{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Canvas::get_referencePixelsPerUnit", 0, nullptr,
                             &ref_ppu, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(ref_ppu.kind == PROSCENIA_VAL_F32 &&
                         std::fabs(ref_ppu.as.f32 - 100.0f) < 1e-4f);

        // Verify UnityObjectBridge::get_slider_direction reads m_Direction and falls back cleanly.
        {
            static int32_t s_dir = 0;
            static bool s_has_field = true;
            s_vt.get_field_bytes = [](proscenia_script_host_t*, proscenia_vm_object_t,
                                      const char* field_name, void* out_buf, size_t buf_size,
                                      size_t* out_size) -> proscenia_script_status_t {
                if (s_has_field && field_name && std::strcmp(field_name, "m_Direction") == 0 &&
                    buf_size >= sizeof(int32_t)) {
                    std::memcpy(out_buf, &s_dir, sizeof(int32_t));
                    if (out_size) *out_size = sizeof(int32_t);
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            s_dir = 1; // RightToLeft
            PROSCENIA_EXPECT(bridge.get_slider_direction(host, *src_nat) == 1);
            s_dir = 2; // BottomToTop
            PROSCENIA_EXPECT(bridge.get_slider_direction(host, *src_nat) == 2);
            s_dir = 3; // TopToBottom
            PROSCENIA_EXPECT(bridge.get_slider_direction(host, *src_nat) == 3);
            s_dir = 99; // Out of enum range clamps to LeftToRight (0).
            PROSCENIA_EXPECT(bridge.get_slider_direction(host, *src_nat) == 0);
            s_has_field = false;
            PROSCENIA_EXPECT(bridge.get_slider_direction(host, *src_nat) == 0);
        }

        // Verify UnityObjectBridge::read_live_ui_text honors TMP maxVisibleCharacters
        // with UTF-8 codepoint counting, rich-text <...> tag skipping, and long >512 char strings.
        {
            static std::u16string s_text = u"<color=#fff>你好世界</color>";
            static constexpr proscenia_vm_object_t kTxtObj = 77701;
            static constexpr proscenia_vm_object_t kStrObj = 77702;
            static constexpr proscenia_vm_class_t kTxtCls = 77711;
            static constexpr proscenia_vm_class_t kStrCls = 77712;
            static constexpr proscenia_vm_method_t kMGetText = 77721;
            static constexpr proscenia_vm_method_t kMGetLen = 77722;
            static constexpr proscenia_vm_method_t kMGetChars = 77723;
            static constexpr proscenia_vm_method_t kMGetMvc = 77724;
            static int32_t s_mvc = 0;
            static bool s_has_mvc_field = true;
            static bool s_has_mvc_getter = false;
            static int32_t s_getter_mvc = 3;

            s_vt.resolve_handle = [](proscenia_script_host_t*, proscenia_vm_gc_handle_t h,
                                     proscenia_vm_object_t* out) -> proscenia_script_status_t {
                if (out) *out = h;
                return PROSCENIA_SCRIPT_OK;
            };
            s_vt.get_object_class = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                       proscenia_vm_class_t* out) -> proscenia_script_status_t {
                if (!out) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
                if (obj == kTxtObj) {
                    *out = kTxtCls;
                    return PROSCENIA_SCRIPT_OK;
                }
                if (obj == kStrObj) {
                    *out = kStrCls;
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            s_vt.find_method = [](proscenia_script_host_t*, proscenia_vm_class_t cls,
                                  const char* name, uint32_t argc,
                                  proscenia_vm_method_t* out) -> proscenia_script_status_t {
                if (!out || !name) return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
                if (cls == kTxtCls && std::strcmp(name, "get_text") == 0 && argc == 0) {
                    *out = kMGetText;
                    return PROSCENIA_SCRIPT_OK;
                }
                if (cls == kTxtCls && std::strcmp(name, "get_maxVisibleCharacters") == 0 &&
                    argc == 0 && s_has_mvc_getter) {
                    *out = kMGetMvc;
                    return PROSCENIA_SCRIPT_OK;
                }
                if (cls == kStrCls && std::strcmp(name, "get_Length") == 0 && argc == 0) {
                    *out = kMGetLen;
                    return PROSCENIA_SCRIPT_OK;
                }
                if (cls == kStrCls && std::strcmp(name, "get_Chars") == 0 && argc == 1) {
                    *out = kMGetChars;
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            s_vt.invoke_method = [](proscenia_script_host_t*, proscenia_vm_method_t m,
                                    proscenia_vm_object_t, uint32_t argc,
                                    const proscenia_value_t* argv, proscenia_value_t* out_res,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
                if (!out_res) return PROSCENIA_SCRIPT_OK;
                if (m == kMGetText) {
                    out_res->kind = PROSCENIA_VAL_OBJECT;
                    out_res->as.obj = kStrObj;
                    return PROSCENIA_SCRIPT_OK;
                }
                if (m == kMGetLen) {
                    out_res->kind = PROSCENIA_VAL_I32;
                    out_res->as.i32 = static_cast<int32_t>(s_text.size());
                    return PROSCENIA_SCRIPT_OK;
                }
                if (m == kMGetChars && argc >= 1) {
                    const size_t idx = static_cast<size_t>(argv[0].as.i32);
                    out_res->kind = PROSCENIA_VAL_I32;
                    out_res->as.i32 =
                        idx < s_text.size() ? static_cast<int32_t>(s_text[idx]) : 0;
                    return PROSCENIA_SCRIPT_OK;
                }
                if (m == kMGetMvc) {
                    out_res->kind = PROSCENIA_VAL_I32;
                    out_res->as.i32 = s_getter_mvc;
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            s_vt.get_field_bytes = [](proscenia_script_host_t*, proscenia_vm_object_t,
                                      const char* field_name, void* out_buf, size_t buf_size,
                                      size_t* out_size) -> proscenia_script_status_t {
                if (s_has_mvc_field && field_name &&
                    std::strcmp(field_name, "m_maxVisibleCharacters") == 0 &&
                    buf_size >= sizeof(int32_t)) {
                    std::memcpy(out_buf, &s_mvc, sizeof(int32_t));
                    if (out_size) *out_size = sizeof(int32_t);
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };

            proscenia::NativeAssetObject txt_comp{};
            txt_comp.gc_handle = kTxtObj;
            txt_comp.ui_text = "fallback";
            const std::string kFull = "<color=#fff>\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C</color>";

            s_has_mvc_field = true;
            s_has_mvc_getter = false;
            s_mvc = 0;
            PROSCENIA_EXPECT(bridge.read_live_ui_text(host, txt_comp).empty());

            s_mvc = 2;
            PROSCENIA_EXPECT(bridge.read_live_ui_text(host, txt_comp) ==
                             "<color=#fff>\xE4\xBD\xA0\xE5\xA5\xBD</color>");

            s_mvc = 99999;
            PROSCENIA_EXPECT(bridge.read_live_ui_text(host, txt_comp) == kFull);

            s_has_mvc_field = false;
            s_has_mvc_getter = true;
            s_getter_mvc = 3;
            PROSCENIA_EXPECT(bridge.read_live_ui_text(host, txt_comp) ==
                             "<color=#fff>\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96</color>");

            s_has_mvc_getter = false;
            PROSCENIA_EXPECT(bridge.read_live_ui_text(host, txt_comp) == kFull);

            // Long per-character TMP typewriter string (> 800 UTF-16 code units) must not truncate at 512.
            std::u16string long_u16;
            std::string long_expected;
            for (int idx = 0; idx < 70; ++idx) {
                long_u16 += u"<alpha=#ff>X";
                long_expected += "<alpha=#ff>X";
            }
            s_text = long_u16;
            s_has_mvc_field = false;
            s_has_mvc_getter = false;
            PROSCENIA_EXPECT(long_expected.size() == 840u);
            PROSCENIA_EXPECT(bridge.read_live_ui_text(host, txt_comp) == long_expected);
        }

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.unity6_injected_icalls_and_rect_offset", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        const auto test_storage_root =
            std::filesystem::temp_directory_path() / "proscenia_test_u6_icalls";
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        bridge.set_storage_dirs((test_storage_root / "persistent").string(),
                                (test_storage_root / "cache").string(),
                                (test_storage_root / "logs" / "Player.log").string());
        PROSCENIA_EXPECT(
            bridge.register_icalls(host, &assets, PROSCENIA_VM_HANDLE_NULL).has_value());
        std::error_code rm_ec;
        std::filesystem::remove_all(test_storage_root, rm_ec);

        // 1. VideoPlayer controlled audio track icalls (required by Naninovel MoviePlayer init).
        proscenia_value_t max_tracks{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Video.VideoPlayer::get_controlledAudioTrackMaxCount",
                             0, nullptr, &max_tracks, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(max_tracks.kind == PROSCENIA_VAL_I32 && max_tracks.as.i32 == 8);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Video.VideoPlayer::SetControlledAudioTrackCount_Injected",
                             0, nullptr, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        // 2. Screen::get_resolutions_Injected & get_safeArea_Injected & GetScreenOrientation.
        struct BlittableArr {
            void* data = nullptr;
            int32_t size = 0;
            int32_t update_flags = 0;
        } res_wrap{};
        proscenia_value_t wrap_arg{};
        wrap_arg.kind = PROSCENIA_VAL_PTR;
        wrap_arg.as.ptr = &res_wrap;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Screen::get_resolutions_Injected", 1, &wrap_arg,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res_wrap.data != nullptr && res_wrap.size >= 1);

        float safe_area[4]{};
        proscenia_value_t sa_arg{};
        sa_arg.kind = PROSCENIA_VAL_PTR;
        sa_arg.as.ptr = safe_area;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Screen::get_safeArea_Injected", 1, &sa_arg,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(safe_area[2], 1280.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(safe_area[3], 720.0f, 1e-4f);

        proscenia_value_t orient{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Screen::GetScreenOrientation",
                                                    0, nullptr, &orient,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(orient.kind == PROSCENIA_VAL_I32 && orient.as.i32 == 3);

        // 3. ColorUtility::DoTryParseHtmlColor_Injected (hex #RGB/#RRGGBB/#RRGGBBAA + named).
        auto test_html_color = [&](const char* s, bool expect_ok, uint8_t r, uint8_t g, uint8_t b,
                                   uint8_t a) {
            uint8_t out_rgba[4]{0, 0, 0, 0};
            proscenia_value_t cargs[2]{};
            cargs[0].kind = PROSCENIA_VAL_UTF8_VIEW;
            cargs[0].as.utf8 = {s, std::strlen(s)};
            cargs[1].kind = PROSCENIA_VAL_PTR;
            cargs[1].as.ptr = out_rgba;
            proscenia_value_t ok{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.ColorUtility::DoTryParseHtmlColor_Injected", 2,
                                 cargs, &ok, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(ok.kind == PROSCENIA_VAL_BOOL &&
                             (ok.as.b != 0) == expect_ok);
            if (expect_ok) {
                PROSCENIA_EXPECT(out_rgba[0] == r && out_rgba[1] == g && out_rgba[2] == b &&
                                 out_rgba[3] == a);
            }
        };
        test_html_color("#f0a", true, 0xFFu, 0x00u, 0xAAu, 0xFFu);
        test_html_color("#123456", true, 0x12u, 0x34u, 0x56u, 0xFFu);
        test_html_color("#12345680", true, 0x12u, 0x34u, 0x56u, 0x80u);
        test_html_color("Magenta", true, 0xFFu, 0x00u, 0xFFu, 0xFFu);
        test_html_color("clear", true, 0u, 0u, 0u, 0u);
        test_html_color("not-a-color", false, 0u, 0u, 0u, 0u);

        // 4. Quaternion::Inverse_Injected & Matrix4x4::{TRS,Ortho}_Injected.
        float q_in[4]{0.0f, 0.0f, 0.70710678f, 0.70710678f};
        float q_out[4]{};
        proscenia_value_t qargs[2]{};
        qargs[0].kind = PROSCENIA_VAL_PTR;
        qargs[0].as.ptr = q_in;
        qargs[1].kind = PROSCENIA_VAL_PTR;
        qargs[1].as.ptr = q_out;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Quaternion::Inverse_Injected",
                                                    2, qargs, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(q_out[2], -0.70710678f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(q_out[3], 0.70710678f, 1e-4f);

        float pos[3]{3.0f, -4.0f, 5.0f};
        float q_id[4]{0.0f, 0.0f, 0.0f, 1.0f};
        float scl[3]{2.0f, 3.0f, 4.0f};
        float trs[16]{};
        proscenia_value_t trs_args[4]{};
        trs_args[0].kind = PROSCENIA_VAL_PTR;
        trs_args[0].as.ptr = pos;
        trs_args[1].kind = PROSCENIA_VAL_PTR;
        trs_args[1].as.ptr = q_id;
        trs_args[2].kind = PROSCENIA_VAL_PTR;
        trs_args[2].as.ptr = scl;
        trs_args[3].kind = PROSCENIA_VAL_PTR;
        trs_args[3].as.ptr = trs;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Matrix4x4::TRS_Injected", 4,
                                                    trs_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(trs[0], 2.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(trs[5], 3.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(trs[10], 4.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(trs[12], 3.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(trs[13], -4.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(trs[14], 5.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(trs[15], 1.0f, 1e-5f);

        float ortho[16]{};
        proscenia_value_t oargs[7]{};
        const float oparams[6]{-10.0f, 10.0f, -5.0f, 5.0f, 0.0f, 100.0f};
        for (int i = 0; i < 6; ++i) {
            oargs[i].kind = PROSCENIA_VAL_F32;
            oargs[i].as.f32 = oparams[i];
        }
        oargs[6].kind = PROSCENIA_VAL_PTR;
        oargs[6].as.ptr = ortho;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Matrix4x4::Ortho_Injected", 7,
                                                    oargs, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(ortho[0], 0.1f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(ortho[5], 0.2f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(ortho[10], -0.02f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(ortho[14], -1.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(ortho[15], 1.0f, 1e-5f);

        // 5. LayerMask::{LayerToName,NameToLayer}_Injected (must return non-null empty span for
        // unnamed layers so Unity 6 OutStringMarshaller produces "" instead of null).
        struct SpanOut {
            const void* begin = nullptr;
            int32_t length = 0;
        } layer_span{};
        proscenia_value_t lm_args[2]{};
        lm_args[0].kind = PROSCENIA_VAL_I32;
        lm_args[0].as.i32 = 5; // UI
        lm_args[1].kind = PROSCENIA_VAL_PTR;
        lm_args[1].as.ptr = &layer_span;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.LayerMask::LayerToName_Injected", 2, lm_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(layer_span.begin != nullptr && layer_span.length == 2);

        layer_span = {};
        lm_args[0].as.i32 = 3; // unnamed built-in slot
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.LayerMask::LayerToName_Injected", 2, lm_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(layer_span.begin != nullptr && layer_span.length == 0);

        proscenia_value_t n2l_arg{};
        n2l_arg.kind = PROSCENIA_VAL_UTF8_VIEW;
        n2l_arg.as.utf8 = {"UI", 2};
        proscenia_value_t n2l_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.LayerMask::NameToLayer_Injected", 1, &n2l_arg,
                             &n2l_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(n2l_res.kind == PROSCENIA_VAL_I32 && n2l_res.as.i32 == 5);

        // 6. RectOffset native creation + getter/setter roundtrip via RectOffsetData m_Ptr.
        proscenia_value_t ro_ptr{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectOffset::InternalCreate",
                                                    0, nullptr, &ro_ptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(ro_ptr.kind == PROSCENIA_VAL_PTR && ro_ptr.as.ptr != nullptr);
        proscenia_value_t set_left_args[2]{ro_ptr, {}};
        set_left_args[1].kind = PROSCENIA_VAL_I32;
        set_left_args[1].as.i32 = 14;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectOffset::set_left_Injected",
                                                    2, set_left_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_value_t got_left{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectOffset::get_left_Injected",
                                                    1, &ro_ptr, &got_left,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(got_left.kind == PROSCENIA_VAL_I32 && got_left.as.i32 == 14);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectOffset::InternalDestroy",
                                                    1, &ro_ptr, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.nested_root_canvas_pivot_and_act1_graphics_icalls", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_core = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        proscenia_vm_class_t cls_tr = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);

        const auto test_storage_root =
            std::filesystem::temp_directory_path() / "proscenia_test_act1_gfx";
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        bridge.set_screen_size(2560, 1440);
        bridge.set_storage_dirs((test_storage_root / "persistent").string(),
                                (test_storage_root / "cache").string(),
                                (test_storage_root / "logs" / "Player.log").string());
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
        std::error_code rm_ec;
        std::filesystem::remove_all(test_storage_root, rm_ec);

        proscenia_vm_object_t next_obj = 5000u;
        auto create_go = [&](const char* name) -> proscenia::NativeAssetObject* {
            const size_t before = bridge.objects().size();
            proscenia_value_t go_args[2]{};
            go_args[0].kind = PROSCENIA_VAL_OBJECT;
            go_args[0].as.obj = next_obj++;
            go_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            go_args[1].as.utf8 = {name, std::strlen(name)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2,
                                 go_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            for (size_t i = before; i < bridge.objects().size(); ++i) {
                if (bridge.objects()[i] && bridge.objects()[i]->class_id == 1) {
                    return bridge.find_native_mut(bridge.objects()[i].get());
                }
            }
            return nullptr;
        };

        // 1. Nested root Screen Space Canvas pivot (e.g. Naninovel<Runtime>/TextPrinter/NormalPrinter
        //    under a plain Transform container with serialized m_Pivot = (0, 0)):
        //    anchor ref for its RectTransform child must use root pivot (0.5, 0.5), not (0, 0).
        auto* container_go = create_go("TextPrinter");
        auto* canvas_go = create_go("NormalPrinter");
        auto* canvas_holder = create_go("CanvasHolder");
        auto* child_go = create_go("MessageLabel");
        PROSCENIA_EXPECT(container_go && container_go->transform && canvas_go &&
                         canvas_go->transform && canvas_holder && canvas_holder->transform &&
                         child_go && child_go->transform);

        auto* container_tr = container_go->transform;
        container_tr->class_id = 4; // plain Transform container

        auto* canvas_rt = canvas_go->transform;
        canvas_rt->class_id = 224; // RectTransform
        canvas_rt->parent = container_tr;
        canvas_rt->pivot = {0.0f, 0.0f}; // serialized prefab pivot (0, 0)
        canvas_rt->size_delta = {100.0f, 100.0f};
        container_tr->children.push_back(canvas_rt);

        auto* canvas_comp = canvas_holder->transform;
        canvas_comp->class_id = 223; // Canvas
        canvas_comp->owner_go = canvas_go;
        canvas_comp->enabled = true;
        canvas_comp->canvas_render_mode = 0; // ScreenSpaceOverlay
        canvas_go->components.push_back(canvas_comp);

        auto* child_rt = child_go->transform;
        child_rt->class_id = 224;
        child_rt->parent = canvas_rt;
        child_rt->anchor_min = {0.5f, 0.5f};
        child_rt->anchor_max = {0.5f, 0.5f};
        child_rt->pivot = {0.5f, 0.5f};
        child_rt->anchored_position = {0.0f, -100.0f};
        child_rt->size_delta = {1400.0f, 200.0f};
        canvas_rt->children.push_back(child_rt);

        // Root canvas rect should reflect viewport logical size (1920x1080 default scale on
        // 2560x1440 without an explicit CanvasScaler), not serialized size_delta (100x100).
        proscenia::Rect c_rect{};
        proscenia_value_t rect_args[2]{};
        rect_args[0].kind = PROSCENIA_VAL_PTR;
        rect_args[0].as.ptr = canvas_rt;
        rect_args[1].kind = PROSCENIA_VAL_PTR;
        rect_args[1].as.ptr = &c_rect;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectTransform::get_rect_Injected",
                                                    2, rect_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(c_rect.width, 1920.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(c_rect.height, 1080.0f, 1e-3f);

        // Canvas::get_scaleFactor_Injected should report real screen scale (1440/1080 = 4/3),
        // not hardcoded 1.0f, so scripts/CanvasScaler match rendering coordinates.
        proscenia_value_t sf_arg{};
        sf_arg.kind = PROSCENIA_VAL_PTR;
        sf_arg.as.ptr = canvas_comp;
        proscenia_value_t sf_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Canvas::get_scaleFactor_Injected",
                                                    1, &sf_arg, &sf_res,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(sf_res.kind == PROSCENIA_VAL_F32);
        PROSCENIA_EXPECT_NEAR(sf_res.as.f32, 1440.0f / 1080.0f, 1e-3f);

        // Child anchored at (0.5, 0.5) with anchoredPosition (0, -100) sits at
        // (0, -100 * (1440/1080)) because root ScreenSpace Canvas keeps world pivot at (0, 0)
        // with effective scaleFactor (4/3) (preventing NormalPrinter/Wrapper from shifting by
        // (-screen_width/2, +screen_height/2) when scripts set Transform.position = Vector3.zero).
        proscenia::Vec3 child_pos{};
        proscenia_value_t pos_args[2]{};
        pos_args[0].kind = PROSCENIA_VAL_PTR;
        pos_args[0].as.ptr = child_rt;
        pos_args[1].kind = PROSCENIA_VAL_PTR;
        pos_args[1].as.ptr = &child_pos;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Transform::get_position_Injected",
                                                    2, pos_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(child_pos.x, 0.0f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(child_pos.y, -100.0f * (1440.0f / 1080.0f), 1e-2f);

        // Regression test (Bug B/C): setting Transform.position = (0, 0, 0) on a centered child
        // (e.g. NormalPrinter/Wrapper) must keep anchored_position at (0, 0), not (-1280, -720).
        proscenia::Vec3 zero_pos{0.0f, 0.0f, 0.0f};
        pos_args[1].as.ptr = &zero_pos;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Transform::set_position_Injected",
                                                    2, pos_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(child_rt->anchored_position.x, 0.0f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(child_rt->anchored_position.y, 0.0f, 1e-2f);

        // 2. Texture2D::ReinitializeImpl_Injected + WithFormat + WithTextureFormat.
        proscenia_value_t tc_args[4]{};
        tc_args[0].kind = PROSCENIA_VAL_OBJECT;
        tc_args[0].as.obj = next_obj++;
        tc_args[1].kind = PROSCENIA_VAL_I32;
        tc_args[1].as.i32 = 64;
        tc_args[2].kind = PROSCENIA_VAL_I32;
        tc_args[2].as.i32 = 64;
        tc_args[3].kind = PROSCENIA_VAL_I32;
        tc_args[3].as.i32 = 8; // R8G8B8A8_UNorm
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Texture2D::Internal_CreateImpl",
                                                    4, tc_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        auto* tex = bridge.find_native_mut(bridge.objects().back().get());
        PROSCENIA_EXPECT(tex != nullptr && tex->class_id == 28);
        tex->runtime_rgba.assign(64u * 64u * 4u, 255u);
        const uint32_t gen0 = tex->runtime_tex_gen;

        proscenia_value_t r_args[3]{};
        r_args[0].kind = PROSCENIA_VAL_PTR;
        r_args[0].as.ptr = tex;
        r_args[1].kind = PROSCENIA_VAL_I32;
        r_args[1].as.i32 = 1024;
        r_args[2].kind = PROSCENIA_VAL_I32;
        r_args[2].as.i32 = 512;
        proscenia_value_t r_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Texture2D::ReinitializeImpl_Injected", 3, r_args,
                             &r_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(r_res.kind == PROSCENIA_VAL_BOOL && r_res.as.b == 1);
        PROSCENIA_EXPECT(tex->rt_width == 1024 && tex->rt_height == 512);
        PROSCENIA_EXPECT(tex->runtime_rgba.empty() && tex->runtime_tex_gen == gen0 + 1u);

        proscenia_value_t rf_args[5]{};
        rf_args[0] = r_args[0];
        rf_args[1].kind = PROSCENIA_VAL_I32;
        rf_args[1].as.i32 = 256;
        rf_args[2].kind = PROSCENIA_VAL_I32;
        rf_args[2].as.i32 = 256;
        rf_args[3].kind = PROSCENIA_VAL_I32;
        rf_args[3].as.i32 = 7; // GraphicsFormat.R8G8B8_UNorm
        rf_args[4].kind = PROSCENIA_VAL_BOOL;
        rf_args[4].as.b = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Texture2D::ReinitializeWithFormatImpl_Injected", 5,
                             rf_args, &r_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(r_res.as.b == 1 && tex->rt_width == 256 && tex->rt_height == 256 &&
                         tex->runtime_rgb24);

        rf_args[3].as.i32 = 4; // TextureFormat.RGBA32
        PROSCENIA_EXPECT(
            host->vtable->invoke_icall(
                host, "UnityEngine.Texture2D::ReinitializeWithTextureFormatImpl_Injected", 5,
                rf_args, &r_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(r_res.as.b == 1 && !tex->runtime_rgb24);

        // 3. FontEngine _Injected marshalling icalls: Populate* zeroes out recordCount and returns 0,
        //    and TryAddGlyphsToTexture_Internal_Injected accepts ManagedSpanWrapper buffers.
        struct Span {
            const void* begin = nullptr;
            int32_t length = 0;
        };
        uint32_t glyph_ids[2]{0x3053u, 0x0041u};
        Span id_span{glyph_ids, 2};
        int32_t rec_count = 777;
        proscenia_value_t pop_args[2]{};
        pop_args[0].kind = PROSCENIA_VAL_PTR;
        pop_args[0].as.ptr = &id_span;
        pop_args[1].kind = PROSCENIA_VAL_PTR;
        pop_args[1].as.ptr = &rec_count;
        proscenia_value_t pop_res{};
        PROSCENIA_EXPECT(
            host->vtable->invoke_icall(
                host,
                "UnityEngine.TextCore.LowLevel.FontEngine::"
                "PopulateLigatureSubstitutionRecordMarshallingArray_Injected",
                2, pop_args, &pop_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(pop_res.kind == PROSCENIA_VAL_I32 && pop_res.as.i32 == 0 && rec_count == 0);

        rec_count = 999;
        PROSCENIA_EXPECT(
            host->vtable->invoke_icall(
                host,
                "UnityEngine.TextCore.LowLevel.FontEngine::"
                "PopulatePairAdjustmentRecordMarshallingArray_Injected",
                2, pop_args, &pop_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(pop_res.kind == PROSCENIA_VAL_I32 && pop_res.as.i32 == 0 && rec_count == 0);

        struct GlyphMarshalling {
            uint32_t index;
            float width, height, bearing_x, bearing_y, advance;
            int32_t rect_x, rect_y, rect_w, rect_h;
            float scale;
            int32_t atlas_index;
        } out_glyphs[2]{};
        static_assert(sizeof(GlyphMarshalling) == 48u);
        Span out_span{out_glyphs, 2};
        int32_t added_count = 0;
        proscenia_value_t add_args[11]{};
        add_args[0].kind = PROSCENIA_VAL_PTR;
        add_args[0].as.ptr = &id_span;
        add_args[9].kind = PROSCENIA_VAL_PTR;
        add_args[9].as.ptr = &out_span;
        add_args[10].kind = PROSCENIA_VAL_PTR;
        add_args[10].as.ptr = &added_count;
        proscenia_value_t add_res{};
        PROSCENIA_EXPECT(
            host->vtable->invoke_icall(
                host, "UnityEngine.TextCore.LowLevel.FontEngine::TryAddGlyphsToTexture_Internal_Injected",
                11, add_args, &add_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(add_res.kind == PROSCENIA_VAL_BOOL && add_res.as.b == 1 && added_count == 2);
        PROSCENIA_EXPECT(out_glyphs[0].index == 0x3053u &&
                         std::fabs(out_glyphs[0].advance - 90.0f) < 1e-3f);
        PROSCENIA_EXPECT(out_glyphs[1].index == 0x0041u &&
                         std::fabs(out_glyphs[1].advance - 49.5f) < 1e-3f);

        // 4. Modern Mesh buffer icalls (SetVertexBufferParamsFromArray_Injected,
        //    InternalSetVertexBufferData_Injected, SetIndexBufferParams_Injected,
        //    InternalSetIndexBufferData_Injected, SetSubMesh_Injected, HasVertexAttribute_Injected).
        proscenia_value_t mc_arg{};
        mc_arg.kind = PROSCENIA_VAL_OBJECT;
        mc_arg.as.obj = next_obj++;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Mesh::Internal_Create", 1,
                                                    &mc_arg, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        auto* mesh = bridge.find_native_mut(bridge.objects().back().get());
        PROSCENIA_EXPECT(mesh != nullptr && mesh->class_id == 43);

        struct VertexAttrDesc {
            int32_t attribute, format, dimension, stream;
        } attrs[3]{
            {0, 0, 3, 0}, // Position Float32x3 (offset 0)
            {3, 2, 4, 0}, // Color UNorm8x4     (offset 12)
            {4, 0, 2, 0}, // TexCoord0 Float32x2 (offset 16)
        };
        Span attr_span{attrs, 3};
        proscenia_value_t vbp_args[3]{};
        vbp_args[0].kind = PROSCENIA_VAL_PTR;
        vbp_args[0].as.ptr = mesh;
        vbp_args[1].kind = PROSCENIA_VAL_I32;
        vbp_args[1].as.i32 = 3;
        vbp_args[2].kind = PROSCENIA_VAL_PTR;
        vbp_args[2].as.ptr = &attr_span;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected", 3,
                             vbp_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        struct InterleavedVert {
            float px, py, pz;
            uint8_t r, g, b, a;
            float u, v;
        } verts[3]{
            {0.0f, 0.0f, 0.0f, 255, 0, 0, 255, 0.0f, 0.0f},
            {1.0f, 0.0f, 0.0f, 0, 255, 0, 255, 0.5f, 0.25f},
            {0.0f, 2.0f, 0.0f, 0, 0, 255, 128, 1.0f, 0.75f},
        };
        proscenia_value_t vbd_args[8]{};
        vbd_args[0].kind = PROSCENIA_VAL_PTR;
        vbd_args[0].as.ptr = mesh;
        vbd_args[1].kind = PROSCENIA_VAL_I32;
        vbd_args[1].as.i32 = 0; // stream 0
        vbd_args[2].kind = PROSCENIA_VAL_PTR;
        vbd_args[2].as.ptr = verts;
        vbd_args[3].kind = PROSCENIA_VAL_I32;
        vbd_args[3].as.i32 = 0;
        vbd_args[4].kind = PROSCENIA_VAL_I32;
        vbd_args[4].as.i32 = 0;
        vbd_args[5].kind = PROSCENIA_VAL_I32;
        vbd_args[5].as.i32 = 3;
        vbd_args[6].kind = PROSCENIA_VAL_I32;
        vbd_args[6].as.i32 = static_cast<int32_t>(sizeof(InterleavedVert));
        vbd_args[7].kind = PROSCENIA_VAL_I32;
        vbd_args[7].as.i32 = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Mesh::InternalSetVertexBufferData_Injected", 8,
                             vbd_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        proscenia_value_t ibp_args[3]{};
        ibp_args[0] = vbp_args[0];
        ibp_args[1].kind = PROSCENIA_VAL_I32;
        ibp_args[1].as.i32 = 6;
        ibp_args[2].kind = PROSCENIA_VAL_I32;
        ibp_args[2].as.i32 = 0; // IndexFormat.UInt16
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Mesh::SetIndexBufferParams_Injected", 3, ibp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        uint16_t raw_indices[6]{0, 1, 2, 2, 1, 0};
        proscenia_value_t ibd_args[7]{};
        ibd_args[0] = vbp_args[0];
        ibd_args[1].kind = PROSCENIA_VAL_PTR;
        ibd_args[1].as.ptr = raw_indices;
        ibd_args[2].kind = PROSCENIA_VAL_I32;
        ibd_args[2].as.i32 = 0;
        ibd_args[3].kind = PROSCENIA_VAL_I32;
        ibd_args[3].as.i32 = 0;
        ibd_args[4].kind = PROSCENIA_VAL_I32;
        ibd_args[4].as.i32 = 6;
        ibd_args[5].kind = PROSCENIA_VAL_I32;
        ibd_args[5].as.i32 = 2;
        ibd_args[6].kind = PROSCENIA_VAL_I32;
        ibd_args[6].as.i32 = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Mesh::InternalSetIndexBufferData_Injected", 7,
                             ibd_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        struct SubMeshDesc {
            float bounds[6];
            int32_t topology, index_start, index_count, base_vertex, first_vertex, vertex_count;
        } sm_desc{{}, 0, 0, 3, 0, 0, 3};
        proscenia_value_t sm_args[4]{};
        sm_args[0] = vbp_args[0];
        sm_args[1].kind = PROSCENIA_VAL_I32;
        sm_args[1].as.i32 = 0;
        sm_args[2].kind = PROSCENIA_VAL_PTR;
        sm_args[2].as.ptr = &sm_desc;
        sm_args[3].kind = PROSCENIA_VAL_I32;
        sm_args[3].as.i32 = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Mesh::SetSubMesh_Injected",
                                                    4, sm_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);

        const auto* md = bridge.get_mesh_data(mesh);
        PROSCENIA_EXPECT(md != nullptr && md->positions.size() == 3u && md->uvs.size() == 3u &&
                         md->colors.size() == 3u && md->indices.size() == 3u);
        PROSCENIA_EXPECT_NEAR(md->positions[2].y, 2.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(md->uvs[1].x, 0.5f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(md->uvs[1].y, 0.25f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(md->colors[0].r, 1.0f, 1e-4f);
        PROSCENIA_EXPECT(md->indices[0] == 0u && md->indices[1] == 1u && md->indices[2] == 2u);

        proscenia_value_t hva_args[2]{vbp_args[0], {}};
        hva_args[1].kind = PROSCENIA_VAL_I32;
        hva_args[1].as.i32 = 4; // TexCoord0
        proscenia_value_t hva_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Mesh::HasVertexAttribute_Injected", 2, hva_args,
                             &hva_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(hva_res.kind == PROSCENIA_VAL_BOOL && hva_res.as.b == 1);

        // 5. Mesh::get_bounds_Injected computes AABB center & extents from vertex positions.
        float bounds[6]{};
        proscenia_value_t mb_args[2]{vbp_args[0], {}};
        mb_args[1].kind = PROSCENIA_VAL_PTR;
        mb_args[1].as.ptr = bounds;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Mesh::get_bounds_Injected", 2, mb_args, nullptr,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(bounds[0], 0.5f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(bounds[1], 1.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(bounds[3], 0.5f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(bounds[4], 1.0f, 1e-5f);

        // 6. Sprite::get_pivot_Injected returns pixel coordinates (normalized m_Pivot * rect.size).
        auto* sp_holder = create_go("DicedSpriteHolder");
        auto* sp_nat = sp_holder->transform;
        sp_nat->class_id = 213;
        sp_nat->sprite_rect = {0.0f, 0.0f, 800.0f, 1200.0f};
        sp_nat->sprite_pivot = {0.5f, 0.25f};
        proscenia::Vec2 sp_piv{};
        proscenia_value_t sp_args[2]{};
        sp_args[0].kind = PROSCENIA_VAL_PTR;
        sp_args[0].as.ptr = sp_nat;
        sp_args[1].kind = PROSCENIA_VAL_PTR;
        sp_args[1].as.ptr = &sp_piv;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Sprite::get_pivot_Injected", 2, sp_args, nullptr,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(sp_piv.x, 400.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(sp_piv.y, 300.0f, 1e-4f);

        // 7. UnsafeUtility::{MemCmp,MemMove}, Display::RelativeMouseAtImpl,
        //    Camera::get_{near,far}ClipPlane_Injected, SortingGroup::get_invalidSortingGroupID.
        uint8_t buf_a[8]{1, 2, 3, 4, 5, 6, 7, 8};
        uint8_t buf_b[8]{1, 2, 3, 9, 5, 6, 7, 8};
        proscenia_value_t cmp_args[3]{};
        cmp_args[0].kind = PROSCENIA_VAL_PTR;
        cmp_args[0].as.ptr = buf_a;
        cmp_args[1].kind = PROSCENIA_VAL_PTR;
        cmp_args[1].as.ptr = buf_b;
        cmp_args[2].kind = PROSCENIA_VAL_I64;
        cmp_args[2].as.i64 = 3;
        proscenia_value_t cmp_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCmp", 3,
                             cmp_args, &cmp_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(cmp_res.kind == PROSCENIA_VAL_I32 && cmp_res.as.i32 == 0);
        cmp_args[2].as.i64 = 4;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemCmp", 3,
                             cmp_args, &cmp_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(cmp_res.kind == PROSCENIA_VAL_I32 && cmp_res.as.i32 < 0);

        proscenia_value_t mv_args[3]{};
        mv_args[0].kind = PROSCENIA_VAL_PTR;
        mv_args[0].as.ptr = buf_a + 2;
        mv_args[1].kind = PROSCENIA_VAL_PTR;
        mv_args[1].as.ptr = buf_a;
        mv_args[2].kind = PROSCENIA_VAL_I64;
        mv_args[2].as.i64 = 4;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "Unity.Collections.LowLevel.Unsafe.UnsafeUtility::MemMove", 3,
                             mv_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(buf_a[2] == 1 && buf_a[3] == 2 && buf_a[4] == 3 && buf_a[5] == 4);

        int32_t rel_x = -1, rel_y = -1;
        proscenia_value_t disp_args[4]{};
        disp_args[0].kind = PROSCENIA_VAL_I32;
        disp_args[0].as.i32 = 640;
        disp_args[1].kind = PROSCENIA_VAL_I32;
        disp_args[1].as.i32 = 360;
        disp_args[2].kind = PROSCENIA_VAL_PTR;
        disp_args[2].as.ptr = &rel_x;
        disp_args[3].kind = PROSCENIA_VAL_PTR;
        disp_args[3].as.ptr = &rel_y;
        proscenia_value_t disp_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Display::RelativeMouseAtImpl", 4, disp_args,
                             &disp_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(disp_res.kind == PROSCENIA_VAL_I32 && disp_res.as.i32 == 0);
        PROSCENIA_EXPECT(rel_x == 640 && rel_y == 360);

        proscenia_value_t cam_arg{};
        cam_arg.kind = PROSCENIA_VAL_PTR;
        cam_arg.as.ptr = canvas_go->transform;
        proscenia_value_t near_res{}, far_res{}, sg_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::get_nearClipPlane_Injected", 1, &cam_arg,
                             &near_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::get_farClipPlane_Injected", 1, &cam_arg,
                             &far_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(near_res.kind == PROSCENIA_VAL_F32 && near_res.as.f32 > 0.0f &&
                         far_res.kind == PROSCENIA_VAL_F32 && far_res.as.f32 > near_res.as.f32);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Rendering.SortingGroup::get_invalidSortingGroupID",
                             0, nullptr, &sg_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(sg_res.kind == PROSCENIA_VAL_I32 && sg_res.as.i32 == 0);

        // 8. Nested Canvas inherits parent sortingOrder/sortingLayerID when overrideSorting=false,
        //    and returns its own values when overrideSorting=true.
        canvas_comp->canvas_sorting_order = 42;
        canvas_comp->canvas_sorting_layer_id = 7;
        auto* child_cv_go = create_go("NestedCanvasGo");
        auto* child_cv_holder = create_go("NestedCanvasHolder");
        auto* child_cv_rt = child_cv_go->transform;
        child_cv_rt->class_id = 224;
        child_cv_rt->parent = canvas_rt;
        canvas_rt->children.push_back(child_cv_rt);
        auto* child_cv = child_cv_holder->transform;
        child_cv->class_id = 223;
        child_cv->owner_go = child_cv_go;
        child_cv->canvas_override_sorting = false;
        child_cv->canvas_sorting_order = 0;
        child_cv->canvas_sorting_layer_id = 0;
        child_cv_go->components.push_back(child_cv);

        proscenia_value_t cv_arg{};
        cv_arg.kind = PROSCENIA_VAL_PTR;
        cv_arg.as.ptr = child_cv;
        proscenia_value_t ord_res{}, lid_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Canvas::get_sortingOrder_Injected", 1, &cv_arg,
                             &ord_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Canvas::get_sortingLayerID_Injected", 1, &cv_arg,
                             &lid_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(ord_res.as.i32 == 42 && lid_res.as.i32 == 7);

        child_cv->canvas_override_sorting = true;
        child_cv->canvas_sorting_order = 99;
        child_cv->canvas_sorting_layer_id = 13;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Canvas::get_sortingOrder_Injected", 1, &cv_arg,
                             &ord_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Canvas::get_sortingLayerID_Injected", 1, &cv_arg,
                             &lid_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(ord_res.as.i32 == 99 && lid_res.as.i32 == 13);

        // 9. RectTransformUtility::PointInRectangle_Injected uses effective pivot (0.5, 0.5)
        //    for root Screen Space Canvases even when asset m_Pivot is (0, 0).
        canvas_rt->pivot = {0.0f, 0.0f};
        auto* full_child = create_go("FullScreenTrigger");
        auto* full_rt = full_child->transform;
        full_rt->class_id = 224;
        full_rt->parent = canvas_rt;
        full_rt->anchor_min = {0.0f, 0.0f};
        full_rt->anchor_max = {1.0f, 1.0f};
        full_rt->size_delta = {0.0f, 0.0f};
        full_rt->anchored_position = {0.0f, 0.0f};
        full_rt->pivot = {0.5f, 0.5f};
        proscenia::Vec2 center_pt{640.0f, 360.0f};
        proscenia_value_t pir_args[2]{};
        pir_args[0].kind = PROSCENIA_VAL_PTR;
        pir_args[0].as.ptr = &center_pt;
        pir_args[1].kind = PROSCENIA_VAL_PTR;
        pir_args[1].as.ptr = full_rt;
        proscenia_value_t pir_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.RectTransformUtility::PointInRectangle_Injected",
                             2, pir_args, &pir_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(pir_res.kind == PROSCENIA_VAL_BOOL && pir_res.as.b == 1);

        // 10. Root ScreenSpace Canvas serialized with local_scale=(0,0,0) reports effective
        //     scaleFactor on localScale/lossyScale and round-trips TransformPoint/InverseTransformPoint.
        bridge.set_screen_size(2560, 1440);
        canvas_rt->local_scale = {0.0f, 0.0f, 0.0f};
        canvas_comp->canvas_render_mode = 0;
        const float expected_sf = 1440.0f / 1080.0f;

        proscenia::Vec3 ls_out{};
        proscenia_value_t sc_args[2]{};
        sc_args[0].kind = PROSCENIA_VAL_PTR;
        sc_args[0].as.ptr = canvas_rt;
        sc_args[1].kind = PROSCENIA_VAL_PTR;
        sc_args[1].as.ptr = &ls_out;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::get_localScale_Injected", 2, sc_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(ls_out.x - expected_sf) < 1e-4f &&
                         std::fabs(ls_out.y - expected_sf) < 1e-4f);

        proscenia::Vec3 lossy_out{};
        sc_args[0].as.ptr = full_rt;
        sc_args[1].as.ptr = &lossy_out;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::get_lossyScale_Injected", 2, sc_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(lossy_out.x - expected_sf) < 1e-4f &&
                         std::fabs(lossy_out.y - expected_sf) < 1e-4f);

        proscenia::Vec3 local_in{400.0f, -200.0f, 0.0f};
        proscenia::Vec3 world_out{};
        proscenia::Vec3 back_local{};
        proscenia_value_t tp_args[3]{};
        tp_args[0].kind = PROSCENIA_VAL_PTR;
        tp_args[0].as.ptr = full_rt;
        tp_args[1].kind = PROSCENIA_VAL_PTR;
        tp_args[1].as.ptr = &local_in;
        tp_args[2].kind = PROSCENIA_VAL_PTR;
        tp_args[2].as.ptr = &world_out;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::TransformPoint_Injected", 3, tp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(world_out.x - (400.0f * expected_sf)) < 1e-2f &&
                         std::fabs(world_out.y - (-200.0f * expected_sf)) < 1e-2f);
        tp_args[0].as.ptr = canvas_rt;
        tp_args[1].as.ptr = &world_out;
        tp_args[2].as.ptr = &back_local;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::InverseTransformPoint_Injected", 3,
                             tp_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(back_local.x - local_in.x) < 1e-2f &&
                         std::fabs(back_local.y - local_in.y) < 1e-2f);

        // Verify TMP_Dropdown GetWorldCorners -> rootCanvas.InverseTransformPoint alignment
        // for an offset child RectTransform under a root Canvas with serialized local_scale=(0,0,0).
        auto* dd_go = create_go("Dropdown");
        auto* dd_rt = dd_go->transform;
        dd_rt->class_id = 224;
        dd_rt->parent = full_rt;
        dd_rt->anchor_min = {0.5f, 0.5f};
        dd_rt->anchor_max = {0.5f, 0.5f};
        dd_rt->pivot = {0.5f, 0.5f};
        dd_rt->anchored_position = {250.0f, 120.0f};
        dd_rt->size_delta = {300.0f, 60.0f};
        full_rt->children.push_back(dd_rt);
        proscenia::Vec3 dd_corner_local{-150.0f, -30.0f, 0.0f};
        proscenia::Vec3 dd_corner_world{};
        proscenia::Vec3 dd_corner_canvas{};
        tp_args[0].as.ptr = dd_rt;
        tp_args[1].as.ptr = &dd_corner_local;
        tp_args[2].as.ptr = &dd_corner_world;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::TransformPoint_Injected", 3, tp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        tp_args[0].as.ptr = canvas_rt;
        tp_args[1].as.ptr = &dd_corner_world;
        tp_args[2].as.ptr = &dd_corner_canvas;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::InverseTransformPoint_Injected", 3,
                             tp_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(dd_corner_canvas.x, 250.0f - 150.0f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(dd_corner_canvas.y, 120.0f - 30.0f, 1e-2f);

        // 11. Canvas::get_pixelRect_Injected reports screen pixel dimensions.
        proscenia::Rect pr_out{};
        proscenia_value_t pr_args[2]{};
        pr_args[0].kind = PROSCENIA_VAL_PTR;
        pr_args[0].as.ptr = canvas_comp;
        pr_args[1].kind = PROSCENIA_VAL_PTR;
        pr_args[1].as.ptr = &pr_out;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Canvas::get_pixelRect_Injected", 2, pr_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(pr_out.width - 2560.0f) < 1e-2f &&
                         std::fabs(pr_out.height - 1440.0f) < 1e-2f);

        // 12. RenderTexture::GetDescriptor_Injected returns valid non-zero dimensions and
        //     round-trips descriptors set via SetRenderTextureDescriptor_Injected.
        auto* rt_go = create_go("TempRtHolder");
        auto* rt_nat = rt_go->transform;
        rt_nat->class_id = 84;
        rt_nat->rt_width = 320;
        rt_nat->rt_height = 180;
        int32_t desc_in[13] = {320, 180, 1, 1, 0, 8, 0, 91, 2, 2, 0, 0, 0};
        int32_t desc_out[13]{};
        proscenia_value_t rtd_args[2]{};
        rtd_args[0].kind = PROSCENIA_VAL_PTR;
        rtd_args[0].as.ptr = rt_nat;
        rtd_args[1].kind = PROSCENIA_VAL_PTR;
        rtd_args[1].as.ptr = desc_in;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.RenderTexture::SetRenderTextureDescriptor_Injected",
                             2, rtd_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        rtd_args[1].as.ptr = desc_out;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.RenderTexture::GetDescriptor_Injected", 2, rtd_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(desc_out[0] == 320 && desc_out[1] == 180 && desc_out[5] == 8 &&
                         desc_out[7] == 91 && desc_out[9] == 2);

        // 13. JsonUtility::ToJsonInternal_Injected serializes fields via get_field_data.
        proscenia_vm_class_t cls_save = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "Test", "SaveSlot",
                                                       &cls_save) == PROSCENIA_SCRIPT_OK);
        uint32_t fid_title = 0, fid_chap = 0, fid_clr = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_field(host, cls_save, "title",
                                                       PROSCENIA_FIELD_STRING,
                                                       PROSCENIA_FIELD_UNSUPPORTED, 0u,
                                                       &fid_title) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_field(host, cls_save, "chapter",
                                                       PROSCENIA_FIELD_I32,
                                                       PROSCENIA_FIELD_UNSUPPORTED, 4u,
                                                       &fid_chap) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_field(host, cls_save, "cleared",
                                                       PROSCENIA_FIELD_BOOL,
                                                       PROSCENIA_FIELD_UNSUPPORTED, 1u,
                                                       &fid_clr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_object_t save_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_save, &save_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        const char* title_str = "Act 1";
        proscenia_utf8_view_t title_uv{title_str, std::strlen(title_str)};
        const int32_t chap = 3;
        const uint8_t clr = 1;
        PROSCENIA_EXPECT(host->vtable->set_field_data(host, save_obj, fid_title,
                                                      PROSCENIA_FIELD_STRING, &title_uv,
                                                      sizeof(title_uv)) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->set_field_data(host, save_obj, fid_chap, PROSCENIA_FIELD_I32,
                                                      &chap, sizeof(chap)) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->set_field_data(host, save_obj, fid_clr, PROSCENIA_FIELD_BOOL,
                                                      &clr, sizeof(clr)) == PROSCENIA_SCRIPT_OK);
        struct TestSpan {
            const void* begin = nullptr;
            int32_t length = 0;
        } json_span{};
        proscenia_value_t tj_args[3]{};
        tj_args[0].kind = PROSCENIA_VAL_OBJECT;
        tj_args[0].as.obj = save_obj;
        tj_args[1].kind = PROSCENIA_VAL_BOOL;
        tj_args[1].as.b = 0;
        tj_args[2].kind = PROSCENIA_VAL_PTR;
        tj_args[2].as.ptr = &json_span;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.JsonUtility::ToJsonInternal_Injected", 3, tj_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(json_span.begin != nullptr && json_span.length > 10);
        std::string json_ascii;
        const auto* ju16 = static_cast<const char16_t*>(json_span.begin);
        for (int32_t i = 0; i < json_span.length; ++i) {
            json_ascii.push_back(static_cast<char>(ju16[i]));
        }
        PROSCENIA_EXPECT(json_ascii == "{\"title\":\"Act 1\",\"chapter\":3,\"cleared\":true}");

        // 14. ImageConversion::EncodeToPNG_Injected fills BlittableArrayWrapper and
        //     LoadImage_Injected decodes from ManagedSpanWrapper.
        auto* tex_go = create_go("PngTex");
        auto* tex_nat = tex_go->transform;
        tex_nat->class_id = 28;
        tex_nat->rt_width = 2;
        tex_nat->rt_height = 2;
        tex_nat->runtime_rgba.assign(16u, 0xFFu);
        struct TestBlitArr {
            void* data = nullptr;
            int32_t size = 0;
            int32_t flags = 0;
        } png_wrap{};
        proscenia_value_t enc_args[2]{};
        enc_args[0].kind = PROSCENIA_VAL_PTR;
        enc_args[0].as.ptr = tex_nat;
        enc_args[1].kind = PROSCENIA_VAL_PTR;
        enc_args[1].as.ptr = &png_wrap;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.ImageConversion::EncodeToPNG_Injected", 2, enc_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(png_wrap.data != nullptr && png_wrap.size > 32 &&
                         static_cast<const uint8_t*>(png_wrap.data)[0] == 0x89u &&
                         static_cast<const uint8_t*>(png_wrap.data)[1] == 'P');
        bool decode_called = false;
        bridge.set_image_decode_callback(
            [&](const uint8_t* bytes, size_t len, uint32_t& out_w, uint32_t& out_h,
                std::vector<uint8_t>& out_rgba) -> bool {
                decode_called = (bytes && len > 8u && bytes[0] == 0x89u);
                out_w = 2u;
                out_h = 2u;
                out_rgba.assign(16u, 0xAAu);
                return decode_called;
            });
        TestSpan png_span{png_wrap.data, png_wrap.size};
        proscenia_value_t dec_args[3]{};
        dec_args[0].kind = PROSCENIA_VAL_PTR;
        dec_args[0].as.ptr = tex_nat;
        dec_args[1].kind = PROSCENIA_VAL_PTR;
        dec_args[1].as.ptr = &png_span;
        dec_args[2].kind = PROSCENIA_VAL_BOOL;
        dec_args[2].as.b = 0;
        proscenia_value_t dec_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.ImageConversion::LoadImage_Injected", 3, dec_args,
                             &dec_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(decode_called && dec_res.kind == PROSCENIA_VAL_BOOL && dec_res.as.b == 1 &&
                         tex_nat->runtime_rgba[0] == 0xAAu);
        TestBlitArr jpg_wrap{};
        proscenia_value_t jpg_args[3]{};
        jpg_args[0].kind = PROSCENIA_VAL_PTR;
        jpg_args[0].as.ptr = tex_nat;
        jpg_args[1].kind = PROSCENIA_VAL_I32;
        jpg_args[1].as.i32 = 75;
        jpg_args[2].kind = PROSCENIA_VAL_PTR;
        jpg_args[2].as.ptr = &jpg_wrap;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.ImageConversion::EncodeToJPG_Injected", 3, jpg_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(jpg_wrap.data != nullptr && jpg_wrap.size > 32 &&
                         static_cast<const uint8_t*>(jpg_wrap.data)[0] == 0xFFu &&
                         static_cast<const uint8_t*>(jpg_wrap.data)[1] == 0xD8u);

        // 14b. Built-in cross-platform stb_image decode round-trip (no platform callback required)
        // for both PNG and JPEG payloads.
        bridge.set_image_decode_callback({});
        TestSpan jpg_span{jpg_wrap.data, jpg_wrap.size};
        dec_args[1].as.ptr = &jpg_span;
        dec_res = {};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.ImageConversion::LoadImage_Injected", 3, dec_args,
                             &dec_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(dec_res.kind == PROSCENIA_VAL_BOOL && dec_res.as.b == 1 &&
                         tex_nat->rt_width == 2 && tex_nat->rt_height == 2 &&
                         tex_nat->runtime_rgba.size() == 16u &&
                         tex_nat->runtime_rgba[0] >= 150u && tex_nat->runtime_rgba[0] <= 190u);

        // 15. Gradient::Init + Evaluate_Injected + Cleanup_Injected lifecycle.
        proscenia_value_t g_init_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Gradient::Init", 0, nullptr,
                                                    &g_init_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(g_init_res.kind == PROSCENIA_VAL_PTR && g_init_res.as.ptr != nullptr);
        float g_rgba[4]{};
        proscenia_value_t g_ev_args[3]{};
        g_ev_args[0].kind = PROSCENIA_VAL_PTR;
        g_ev_args[0].as.ptr = g_init_res.as.ptr;
        g_ev_args[1].kind = PROSCENIA_VAL_F32;
        g_ev_args[1].as.f32 = 0.5f;
        g_ev_args[2].kind = PROSCENIA_VAL_PTR;
        g_ev_args[2].as.ptr = g_rgba;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Gradient::Evaluate_Injected",
                                                    3, g_ev_args, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(g_rgba[0] - 1.0f) < 1e-4f &&
                         std::fabs(g_rgba[3] - 1.0f) < 1e-4f);
        proscenia_value_t g_clean_arg{};
        g_clean_arg.kind = PROSCENIA_VAL_PTR;
        g_clean_arg.as.ptr = g_init_res.as.ptr;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Gradient::Cleanup_Injected",
                                                    1, &g_clean_arg, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test(
        "script_abi.explicit_ienumerator_coroutine_and_commandbuffer_icalls", [] {
            proscenia_script_host_t* host = nullptr;
            PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia::Runtime runtime(host);
            PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

            proscenia_vm_assembly_t asm_core = 0;
            proscenia_vm_assembly_t asm_ui = 0;
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(
                                 host, "UnityEngine.CoreModule", nullptr, 0, &asm_core,
                                 nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(
                                 host, "UnityEngine.UIModule", nullptr, 0, &asm_ui,
                                 nullptr) == PROSCENIA_SCRIPT_OK);

            proscenia_vm_class_t cls_go = 0, cls_tr = 0, cls_co = 0, cls_mb = 0;
            proscenia_vm_class_t cls_explicit_enum = 0, cls_canvas = 0;
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine",
                                                           "GameObject", &cls_go) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine",
                                                           "Transform", &cls_tr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine",
                                                           "Coroutine", &cls_co) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "Test",
                                                           "ToggleBehaviour", &cls_mb) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "Test",
                                                           "ExplicitWaitForEndOfFrame",
                                                           &cls_explicit_enum) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_ui, "UnityEngine",
                                                           "Canvas", &cls_canvas) ==
                             PROSCENIA_SCRIPT_OK);

            struct State {
                int move_next_calls = 0;
                int on_enable_calls = 0;
                int on_disable_calls = 0;
                int pre_will_render_calls = 0;
                int will_render_calls = 0;
                proscenia_vm_class_t cls_mb = PROSCENIA_VM_HANDLE_NULL;
                proscenia_vm_assembly_t asm_ui = PROSCENIA_VM_HANDLE_NULL;
                proscenia_script_status_t (*orig_load_asm)(proscenia_script_host_t*, const char*,
                                                           const uint8_t*, size_t,
                                                           proscenia_vm_assembly_t*,
                                                           proscenia_error_buf_t*) = nullptr;
                std::unordered_map<proscenia_vm_object_t, void*> cached_ptrs;
            };
            static State st{};
            st = State{};
            st.cls_mb = cls_mb;
            st.asm_ui = asm_ui;

            proscenia_vm_method_t m_tmp = 0;
            // Explicit interface implementation only ("System.Collections.IEnumerator.MoveNext"),
            // matching Cysharp.Threading.Tasks.UniTask+WaitForEndOfFramePromise.
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_explicit_enum, "System.Collections.IEnumerator.MoveNext", 0u,
                    [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                       const proscenia_value_t*, proscenia_value_t* out_res,
                       void*) -> proscenia_script_status_t {
                        ++st.move_next_calls;
                        if (out_res) {
                            out_res->kind = PROSCENIA_VAL_BOOL;
                            // First step yields; second step at end-of-frame completes.
                            out_res->as.b = (st.move_next_calls == 1) ? 1 : 0;
                        }
                        return PROSCENIA_SCRIPT_OK;
                    },
                    nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_mb, "OnEnable", 0u,
                    [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                       const proscenia_value_t*, proscenia_value_t*,
                       void*) -> proscenia_script_status_t {
                        ++st.on_enable_calls;
                        return PROSCENIA_SCRIPT_OK;
                    },
                    nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_mb, "OnDisable", 0u,
                    [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                       const proscenia_value_t*, proscenia_value_t*,
                       void*) -> proscenia_script_status_t {
                        ++st.on_disable_calls;
                        return PROSCENIA_SCRIPT_OK;
                    },
                    nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_canvas, "SendPreWillRenderCanvases", 0u,
                    [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                       const proscenia_value_t*, proscenia_value_t*,
                       void*) -> proscenia_script_status_t {
                        ++st.pre_will_render_calls;
                        return PROSCENIA_SCRIPT_OK;
                    },
                    nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_mb, "get_preferredWidth", 0u,
                    [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                       const proscenia_value_t*, proscenia_value_t* out_r,
                       void*) -> proscenia_script_status_t {
                        if (out_r) {
                            out_r->kind = PROSCENIA_VAL_F32;
                            out_r->as.f32 = 400.0f;
                        }
                        return PROSCENIA_SCRIPT_OK;
                    },
                    nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_mb, "get_preferredHeight", 0u,
                    [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                       const proscenia_value_t*, proscenia_value_t* out_r,
                       void*) -> proscenia_script_status_t {
                        if (out_r) {
                            out_r->kind = PROSCENIA_VAL_F32;
                            out_r->as.f32 = 136.0f;
                        }
                        return PROSCENIA_SCRIPT_OK;
                    },
                    nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_mb, "get_layoutPriority", 0u,
                    [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                       const proscenia_value_t*, proscenia_value_t* out_r,
                       void*) -> proscenia_script_status_t {
                        if (out_r) {
                            out_r->kind = PROSCENIA_VAL_I32;
                            out_r->as.i32 = 1;
                        }
                        return PROSCENIA_SCRIPT_OK;
                    },
                    nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_canvas, "SendWillRenderCanvases", 0u,
                    [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                       const proscenia_value_t*, proscenia_value_t*,
                       void*) -> proscenia_script_status_t {
                        ++st.will_render_calls;
                        return PROSCENIA_SCRIPT_OK;
                    },
                    nullptr, &m_tmp) == PROSCENIA_SCRIPT_OK);

            const auto* orig_vt = host->vtable;
            proscenia_script_host_vtable_t vt_copy = *orig_vt;
            st.orig_load_asm = orig_vt->load_assembly_bytes;
            vt_copy.load_assembly_bytes = [](proscenia_script_host_t* h, const char* name,
                                             const uint8_t* bytes, size_t len,
                                             proscenia_vm_assembly_t* out_asm,
                                             proscenia_error_buf_t* err) {
                if (name && std::strcmp(name, "UnityEngine.UIModule") == 0 && out_asm) {
                    *out_asm = st.asm_ui;
                    return PROSCENIA_SCRIPT_OK;
                }
                return st.orig_load_asm(h, name, bytes, len, out_asm, err);
            };
            vt_copy.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                       const char* name, void* ptr) {
                if (name && std::strcmp(name, "m_CachedPtr") == 0) st.cached_ptrs[obj] = ptr;
                return PROSCENIA_SCRIPT_OK;
            };
            vt_copy.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                       const char* name, void** out_ptr) {
                if (!out_ptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
                *out_ptr = nullptr;
                if (name && std::strcmp(name, "m_CachedPtr") == 0) {
                    if (auto it = st.cached_ptrs.find(obj); it != st.cached_ptrs.end()) {
                        *out_ptr = it->second;
                    }
                }
                return PROSCENIA_SCRIPT_OK;
            };
            vt_copy.create_object_from_type = [](proscenia_script_host_t* h,
                                                 proscenia_vm_object_t /*type_obj*/,
                                                 proscenia_vm_object_t* out_obj,
                                                 proscenia_error_buf_t* err) {
                return h->vtable->create_object(h, st.cls_mb, out_obj, err);
            };
            host->vtable = &vt_copy;

            proscenia::AssetDatabase assets(".");
            proscenia::UnityObjectBridge bridge;
            PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

            proscenia_vm_object_t go_obj = 0, enum_obj = 0;
            PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                host->vtable->create_object(host, cls_explicit_enum, &enum_obj, nullptr) ==
                PROSCENIA_SCRIPT_OK);
            proscenia_value_t go_args[2]{};
            go_args[0].kind = PROSCENIA_VAL_OBJECT;
            go_args[0].as.obj = go_obj;
            go_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            go_args[1].as.utf8 = {"Dialog", 6};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2,
                                 go_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            proscenia_value_t add_args[2]{};
            add_args[0].kind = PROSCENIA_VAL_OBJECT;
            add_args[0].as.obj = go_obj;
            add_args[1].kind = PROSCENIA_VAL_OBJECT;
            add_args[1].as.obj = 1u;
            proscenia_value_t mb_val{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                                 add_args, &mb_val, nullptr) == PROSCENIA_SCRIPT_OK);
            proscenia::NativeAssetObject* mb_nat = nullptr;
            for (const auto& up : bridge.objects()) {
                if (up && up->class_id == 114) {
                    mb_nat = bridge.find_native_mut(up.get());
                }
            }
            PROSCENIA_EXPECT(mb_nat != nullptr);
            PROSCENIA_EXPECT(mb_nat->is_custom_layout_element);
            mb_nat->enabled = false;
            mb_nat->on_enable_called = false;
            st.on_enable_calls = 0;
            st.on_disable_calls = 0;

            // 1. Explicit IEnumerator.MoveNext coroutine steps synchronously once and completes
            //    on tick_coroutines (regression test for ProvidableDialog / AutoLayoutSupporter).
            proscenia_value_t sc_args[2]{};
            sc_args[0].kind = PROSCENIA_VAL_PTR;
            sc_args[0].as.ptr = mb_nat;
            sc_args[1].kind = PROSCENIA_VAL_OBJECT;
            sc_args[1].as.obj = enum_obj;
            proscenia_value_t sc_res{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.MonoBehaviour::StartCoroutineManaged2_Injected",
                                 2, sc_args, &sc_res, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(st.move_next_calls == 1);
            bridge.tick_coroutines(host, 0.016f);
            PROSCENIA_EXPECT(st.move_next_calls == 2);
            bridge.tick_coroutines(host, 0.016f);
            PROSCENIA_EXPECT(st.move_next_calls == 2);

            // 2. Behaviour::set_enabled_Injected fires OnEnable/OnDisable synchronously.
            proscenia_value_t en_args[2]{};
            en_args[0].kind = PROSCENIA_VAL_PTR;
            en_args[0].as.ptr = mb_nat;
            en_args[1].kind = PROSCENIA_VAL_BOOL;
            en_args[1].as.b = 1;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Behaviour::set_enabled_Injected", 2, en_args,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(st.on_enable_calls == 1 && st.on_disable_calls == 0);
            en_args[1].as.b = 0;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Behaviour::set_enabled_Injected", 2, en_args,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(st.on_enable_calls == 1 && st.on_disable_calls == 1);

            // 3. Canvas::ForceUpdateCanvases invokes SendPreWillRenderCanvases & SendWillRenderCanvases.
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Canvas::ForceUpdateCanvases", 0, nullptr,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(st.pre_will_render_calls == 1 && st.will_render_calls == 1);

            // 4. CommandBuffer::ClearRenderTargetSingle_Internal_Injected + Time::get_smoothDeltaTime
            //    + Material::get_passCount_Injected.
            PROSCENIA_EXPECT(
                host->vtable->invoke_icall(
                    host, "UnityEngine.Rendering.CommandBuffer::ClearRenderTargetSingle_Internal_Injected",
                    0, nullptr, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            (void)runtime.step_frame(1.0f / 60.0f);
            proscenia_value_t sdt{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Time::get_smoothDeltaTime",
                                                        0, nullptr, &sdt,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(sdt.kind == PROSCENIA_VAL_F32 && sdt.as.f32 > 0.01f);
            proscenia_value_t pc{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Material::get_passCount_Injected", 0, nullptr,
                                 &pc, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(pc.kind == PROSCENIA_VAL_I32 && pc.as.i32 == 1);
            proscenia_value_t slices{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Texture2DArray::get_allSlices", 0, nullptr,
                                 &slices, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(slices.kind == PROSCENIA_VAL_I32 && slices.as.i32 == -1);
            proscenia_value_t rt_fmt{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.RenderTexture::GetColorFormat_Injected", 0,
                                 nullptr, &rt_fmt, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(rt_fmt.kind == PROSCENIA_VAL_I32 && rt_fmt.as.i32 == 8);
            proscenia_value_t has_moved{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.CanvasRenderer::get_hasMoved_Injected", 0,
                                 nullptr, &has_moved, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(has_moved.kind == PROSCENIA_VAL_BOOL && has_moved.as.b == 0);

            bridge.release_all(host);
            runtime.shutdown();
            host->vtable = orig_vt;
            host->vtable->destroy(host);
        });

    proscenia::test::register_test(
        "script_abi.memory_lifecycle_destroy_rt_pool_and_unload", [] {
            proscenia_script_host_t* host = nullptr;
            PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia::Runtime runtime(host);
            PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

            // Wrap retain_handle / release_handle / collect_garbage / m_CachedPtr to verify
            // GC root balance and managed wrapper nulling.
            struct GcTrackState {
                const proscenia_script_host_vtable_t* base = nullptr;
                int retained = 0;
                int released = 0;
                int gc_calls = 0;
                std::unordered_map<proscenia_vm_object_t, void*> cached_ptrs;
                std::unordered_map<std::string, proscenia_vm_assembly_t> loaded_asms;
            };
            static GcTrackState* s_track = nullptr;
            GcTrackState track{};
            track.base = host->vtable;
            s_track = &track;
            proscenia_script_host_vtable_t wrapped = *host->vtable;
            wrapped.load_assembly_bytes =
                +[](proscenia_script_host_t* h, const char* name, const uint8_t* bytes, size_t sz,
                    proscenia_vm_assembly_t* out_asm, proscenia_error_buf_t* out_err) {
                    if (name) {
                        if (auto it = s_track->loaded_asms.find(name);
                            it != s_track->loaded_asms.end()) {
                            if (out_asm) *out_asm = it->second;
                            return PROSCENIA_SCRIPT_OK;
                        }
                    }
                    const auto st =
                        s_track->base->load_assembly_bytes(h, name, bytes, sz, out_asm, out_err);
                    if (st == PROSCENIA_SCRIPT_OK && name && out_asm) {
                        s_track->loaded_asms.emplace(name, *out_asm);
                    }
                    return st;
                };
            wrapped.retain_handle = +[](proscenia_script_host_t* h, proscenia_vm_object_t o,
                                        int32_t weak, proscenia_vm_gc_handle_t* out_h) {
                const auto st = s_track->base->retain_handle(h, o, weak, out_h);
                if (st == PROSCENIA_SCRIPT_OK && out_h && *out_h != PROSCENIA_VM_HANDLE_NULL) {
                    ++s_track->retained;
                }
                return st;
            };
            wrapped.release_handle = +[](proscenia_script_host_t* h, proscenia_vm_gc_handle_t gh) {
                const auto st = s_track->base->release_handle(h, gh);
                if (st == PROSCENIA_SCRIPT_OK) ++s_track->released;
                return st;
            };
            wrapped.collect_garbage = +[](proscenia_script_host_t* h, int32_t full) {
                ++s_track->gc_calls;
                return s_track->base->collect_garbage(h, full);
            };
            wrapped.set_field_ptr = +[](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                        const char*, void* ptr) -> proscenia_script_status_t {
                s_track->cached_ptrs[obj] = ptr;
                return PROSCENIA_SCRIPT_OK;
            };
            wrapped.get_field_ptr = +[](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                        const char*, void** out_ptr) -> proscenia_script_status_t {
                if (out_ptr) {
                    auto it = s_track->cached_ptrs.find(obj);
                    *out_ptr = (it != s_track->cached_ptrs.end()) ? it->second : nullptr;
                }
                return PROSCENIA_SCRIPT_OK;
            };
            host->vtable = &wrapped;

            proscenia_vm_assembly_t asm_core = PROSCENIA_VM_HANDLE_NULL;
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule",
                                                               nullptr, 0, &asm_core,
                                                               nullptr) == PROSCENIA_SCRIPT_OK);
            proscenia_vm_assembly_t asm_ab = PROSCENIA_VM_HANDLE_NULL;
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.AssetBundleModule",
                                                               nullptr, 0, &asm_ab,
                                                               nullptr) == PROSCENIA_SCRIPT_OK);
            proscenia_vm_class_t cls_go = 0, cls_tr = 0, cls_rt = 0, cls_tex = 0, cls_op = 0,
                                 cls_ab = 0;
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine",
                                                           "GameObject", &cls_go) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine",
                                                           "Transform", &cls_tr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine",
                                                           "RenderTexture", &cls_rt) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine",
                                                           "Texture2D", &cls_tex) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine",
                                                           "AsyncOperation", &cls_op) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_ab, "UnityEngine",
                                                           "AssetBundle", &cls_ab) ==
                             PROSCENIA_SCRIPT_OK);

            proscenia::AssetDatabase assets(".");
            proscenia::UnityObjectBridge bridge;
            PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

            std::vector<int32_t> destroyed_tex_ids;
            bridge.set_texture_destroyed_callback([&](const proscenia::NativeAssetObject& nat) {
                destroyed_tex_ids.push_back(nat.instance_id);
            });

            // 1. Object.DestroyImmediate releases GC handles, clears runtime_rgba, and notifies GPU.
            proscenia_vm_object_t tex_obj = PROSCENIA_VM_HANDLE_NULL;
            PROSCENIA_EXPECT(host->vtable->create_object(host, cls_tex, &tex_obj, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia_value_t tc_args[4]{};
            tc_args[0].kind = PROSCENIA_VAL_OBJECT;
            tc_args[0].as.obj = tex_obj;
            tc_args[1].kind = PROSCENIA_VAL_I32;
            tc_args[1].as.i32 = 16;
            tc_args[2].kind = PROSCENIA_VAL_I32;
            tc_args[2].as.i32 = 16;
            tc_args[3].kind = PROSCENIA_VAL_I32;
            tc_args[3].as.i32 = 4;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Texture2D::Internal_CreateImpl", 4, tc_args,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            proscenia::NativeAssetObject* tex_nat = nullptr;
            for (const auto& up : bridge.objects()) {
                if (up && up->class_id == 28) tex_nat = bridge.find_native_mut(up.get());
            }
            PROSCENIA_EXPECT(tex_nat != nullptr);
            if (!tex_nat) {
                bridge.release_all(host);
                runtime.shutdown();
                host->vtable = track.base;
                s_track = nullptr;
                host->vtable->destroy(host);
                return;
            }
            tex_nat->runtime_rgba.assign(16u * 16u * 4u, 0xFFu);
            PROSCENIA_EXPECT(tex_nat->gc_handle != PROSCENIA_VM_HANDLE_NULL);

            // ResourcesAPIInternal::UnloadAsset clears runtime_rgba & notifies without destroying object.
            proscenia_value_t unload_arg{};
            unload_arg.kind = PROSCENIA_VAL_PTR;
            unload_arg.as.ptr = tex_nat;
            PROSCENIA_EXPECT(
                host->vtable->invoke_icall(host, "UnityEngine.ResourcesAPIInternal::UnloadAsset_Injected",
                                           1, &unload_arg, nullptr,
                                           nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(tex_nat->runtime_rgba.empty());
            PROSCENIA_EXPECT(!tex_nat->destroyed);
            PROSCENIA_EXPECT(destroyed_tex_ids.size() == 1u &&
                             destroyed_tex_ids[0] == tex_nat->instance_id);

            // Object.DestroyImmediate releases gc_handle and fires texture_destroyed_cb_.
            const int released_before_destroy = track.released;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Object::DestroyImmediate_Injected", 1,
                                 &unload_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(tex_nat->destroyed);
            PROSCENIA_EXPECT(tex_nat->gc_handle == PROSCENIA_VM_HANDLE_NULL);
            PROSCENIA_EXPECT(track.cached_ptrs[tex_obj] == nullptr);
            PROSCENIA_EXPECT(track.released == released_before_destroy + 1);
            PROSCENIA_EXPECT(destroyed_tex_ids.size() == 2u);

            // 2. RenderTexture.GetTemporary / ReleaseTemporary pools by descriptor & caps at 16.
            int32_t desc[13]{};
            desc[0] = 256;
            desc[1] = 128;
            desc[5] = 8;
            desc[7] = 0;
            proscenia_value_t rt_desc_arg{};
            rt_desc_arg.kind = PROSCENIA_VAL_PTR;
            rt_desc_arg.as.ptr = desc;

            proscenia_value_t rt1{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.RenderTexture::GetTemporary_Internal", 1,
                                 &rt_desc_arg, &rt1, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(rt1.kind == PROSCENIA_VAL_OBJECT &&
                             rt1.as.obj != PROSCENIA_VM_HANDLE_NULL);
            const size_t objs_after_rt1 = bridge.loaded_object_count();

            // Release rt1 into pool, then re-acquire matching descriptor -> must reuse same object!
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.RenderTexture::ReleaseTemporary", 1, &rt1,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            proscenia_value_t rt2{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.RenderTexture::GetTemporary_Internal", 1,
                                 &rt_desc_arg, &rt2, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(rt2.as.obj == rt1.as.obj);
            PROSCENIA_EXPECT(bridge.loaded_object_count() == objs_after_rt1);

            // RenderTexture::Release clears runtime_rgba and notifies GPU callback.
            void* rt2_ptr = nullptr;
            PROSCENIA_EXPECT(host->vtable->get_field_ptr(host, rt2.as.obj, "m_CachedPtr",
                                                         &rt2_ptr) == PROSCENIA_SCRIPT_OK);
            auto* rt2_nat = bridge.find_native_mut(rt2_ptr);
            PROSCENIA_EXPECT(rt2_nat != nullptr);
            rt2_nat->runtime_rgba.assign(256u * 128u * 4u, 1u);
            const size_t tex_cb_before_rel = destroyed_tex_ids.size();
            PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RenderTexture::Release",
                                                        1, &rt2, nullptr,
                                                        nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(rt2_nat->runtime_rgba.empty());
            PROSCENIA_EXPECT(destroyed_tex_ids.size() == tex_cb_before_rel + 1u);

            // Exceeding pool cap (16) evicts and destroys the oldest temporary RT.
            std::vector<proscenia_value_t> burst_rts;
            burst_rts.push_back(rt2);
            for (int i = 0; i < 17; ++i) {
                desc[0] = 64 + i * 8;
                proscenia_value_t rti{};
                PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                     host, "UnityEngine.RenderTexture::GetTemporary_Internal", 1,
                                     &rt_desc_arg, &rti, nullptr) == PROSCENIA_SCRIPT_OK);
                burst_rts.push_back(rti);
            }
            const int released_before_evict = track.released;
            for (const auto& rtv : burst_rts) {
                PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                     host, "UnityEngine.RenderTexture::ReleaseTemporary", 1, &rtv,
                                     nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            }
            PROSCENIA_EXPECT(track.released >= released_before_evict + 2);

            // 3. Resources.UnloadUnusedAssets triggers collect_garbage.
            const int gc_before = track.gc_calls;
            proscenia_value_t uua_res{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Resources::UnloadUnusedAssets", 0, nullptr,
                                 &uua_res, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(track.gc_calls == gc_before + 1);
            PROSCENIA_EXPECT(uua_res.kind == PROSCENIA_VAL_OBJECT &&
                             uua_res.as.obj != PROSCENIA_VM_HANDLE_NULL);

            // 4. UnityWebRequest / DownloadHandler release frees buffers cleanly.
            proscenia_value_t uwr_ptr{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Networking.UnityWebRequest::Create", 0, nullptr,
                                 &uwr_ptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(uwr_ptr.kind == PROSCENIA_VAL_PTR && uwr_ptr.as.ptr != nullptr);
            proscenia_value_t dh_ptr{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Networking.DownloadHandlerBuffer::Create", 0,
                                 nullptr, &dh_ptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(dh_ptr.kind == PROSCENIA_VAL_PTR && dh_ptr.as.ptr != nullptr);
            proscenia_value_t set_dh_args[2]{uwr_ptr, dh_ptr};
            PROSCENIA_EXPECT(
                host->vtable->invoke_icall(
                    host, "UnityEngine.Networking.UnityWebRequest::SetDownloadHandler", 2,
                    set_dh_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                host->vtable->invoke_icall(
                    host, "UnityEngine.Networking.DownloadHandler::ReleaseFromScripting", 1,
                    &dh_ptr, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(
                host->vtable->invoke_icall(
                    host, "UnityEngine.Networking.UnityWebRequest::InternalDestroy", 1, &uwr_ptr,
                    nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

            // 5. AssetBundle.LoadFromFile reuse + Unload(true) callback + AsyncOperation cleanup.
            std::vector<std::pair<std::string, bool>> unloaded_bundles;
            bridge.set_bundle_unloaded_callback(
                [&](const std::string& fk, bool all) { unloaded_bundles.emplace_back(fk, all); });

            // Build a minimal uncompressed UnityFS v6 bundle with a minimal SerializedFile v22 node.
            auto push_be32 = [](std::vector<uint8_t>& b, uint32_t v) {
                b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
                b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
                b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
                b.push_back(static_cast<uint8_t>(v & 0xFFu));
            };
            auto push_be64 = [&](std::vector<uint8_t>& b, uint64_t v) {
                push_be32(b, static_cast<uint32_t>(v >> 32));
                push_be32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
            };
            auto push_be16 = [](std::vector<uint8_t>& b, uint16_t v) {
                b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
                b.push_back(static_cast<uint8_t>(v & 0xFFu));
            };
            auto push_le32 = [](std::vector<uint8_t>& b, uint32_t v) {
                b.push_back(static_cast<uint8_t>(v & 0xFFu));
                b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
                b.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
                b.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
            };
            auto push_cstr = [](std::vector<uint8_t>& b, const char* s) {
                while (*s) b.push_back(static_cast<uint8_t>(*s++));
                b.push_back(0u);
            };
            // Minimal valid SerializedFile v17 (0 types, 0 objects, 0 externals).
            std::vector<uint8_t> sf_meta;
            push_cstr(sf_meta, "2022.3.10f1");
            push_le32(sf_meta, 5u); // target_platform
            sf_meta.push_back(0u);  // enable_type_tree = false
            push_le32(sf_meta, 0u); // type_count
            push_le32(sf_meta, 0u); // object_count
            push_le32(sf_meta, 0u); // script_count
            push_le32(sf_meta, 0u); // external_count
            push_cstr(sf_meta, ""); // user_info
            std::vector<uint8_t> sf_bytes;
            const uint32_t sf_data_off = static_cast<uint32_t>(20u + sf_meta.size());
            push_be32(sf_bytes, static_cast<uint32_t>(sf_meta.size()));
            push_be32(sf_bytes, sf_data_off);
            push_be32(sf_bytes, 17u); // format version 17
            push_be32(sf_bytes, sf_data_off);
            sf_bytes.push_back(0u); // little-endian
            sf_bytes.push_back(0u);
            sf_bytes.push_back(0u);
            sf_bytes.push_back(0u);
            sf_bytes.insert(sf_bytes.end(), sf_meta.begin(), sf_meta.end());

            std::vector<uint8_t> binfo(16u, 0u); // uncompressedDataHash
            push_be32(binfo, 1u);                // 1 block
            push_be32(binfo, static_cast<uint32_t>(sf_bytes.size()));
            push_be32(binfo, static_cast<uint32_t>(sf_bytes.size()));
            push_be16(binfo, 0u); // uncompressed
            push_be32(binfo, 1u); // 1 node
            push_be64(binfo, 0u);
            push_be64(binfo, static_cast<uint64_t>(sf_bytes.size()));
            push_be32(binfo, 4u);
            push_cstr(binfo, "cab-memlifecycle-test");

            std::vector<uint8_t> bundle_bytes;
            push_cstr(bundle_bytes, "UnityFS");
            push_be32(bundle_bytes, 6u);
            push_cstr(bundle_bytes, "5.x.x");
            push_cstr(bundle_bytes, "2022.3.10f1");
            const size_t total_pos = bundle_bytes.size();
            push_be64(bundle_bytes, 0u);
            push_be32(bundle_bytes, static_cast<uint32_t>(binfo.size()));
            push_be32(bundle_bytes, static_cast<uint32_t>(binfo.size()));
            push_be32(bundle_bytes, 0x40u); // uncompressed, combined
            bundle_bytes.insert(bundle_bytes.end(), binfo.begin(), binfo.end());
            bundle_bytes.insert(bundle_bytes.end(), sf_bytes.begin(), sf_bytes.end());
            const uint64_t btot = static_cast<uint64_t>(bundle_bytes.size());
            for (int i = 0; i < 8; ++i) {
                bundle_bytes[total_pos + static_cast<size_t>(i)] =
                    static_cast<uint8_t>((btot >> ((7 - i) * 8)) & 0xFFu);
            }
            const auto tmp_bundle =
                std::filesystem::temp_directory_path() / "proscenia_mem_lifecycle_test.bundle";
            {
                std::ofstream ofs(tmp_bundle, std::ios::binary | std::ios::trunc);
                ofs.write(reinterpret_cast<const char*>(bundle_bytes.data()),
                          static_cast<std::streamsize>(bundle_bytes.size()));
            }
            const std::string bundle_path = tmp_bundle.string();
            proscenia_value_t bp_arg{};
            bp_arg.kind = PROSCENIA_VAL_UTF8_VIEW;
            bp_arg.as.utf8 = {bundle_path.c_str(), bundle_path.size()};

            proscenia_value_t ab1{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.AssetBundle::LoadFromFile_Internal", 1,
                                 &bp_arg, &ab1, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(ab1.kind == PROSCENIA_VAL_OBJECT &&
                             ab1.as.obj != PROSCENIA_VM_HANDLE_NULL);
            const size_t objs_after_ab1 = bridge.loaded_object_count();

            // Loading the same bundle path while still loaded must reuse existing handle.
            proscenia_value_t ab2{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.AssetBundle::LoadFromFile_Internal", 1,
                                 &bp_arg, &ab2, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(ab2.as.obj == ab1.as.obj);
            PROSCENIA_EXPECT(bridge.loaded_object_count() == objs_after_ab1);

            // UnloadAsync_Injected(true) fires bundle_unloaded_cb_(file_key, true) and destroys ab1.
            proscenia_value_t ab_unload_args[2]{};
            ab_unload_args[0] = ab1;
            ab_unload_args[1].kind = PROSCENIA_VAL_BOOL;
            ab_unload_args[1].as.b = 1;
            proscenia_value_t ab_op{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.AssetBundle::UnloadAsync_Injected", 2,
                                 ab_unload_args, &ab_op, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(unloaded_bundles.size() == 1u &&
                             unloaded_bundles[0].first == "cab-memlifecycle-test" &&
                             unloaded_bundles[0].second == true);
            PROSCENIA_EXPECT(ab_op.kind == PROSCENIA_VAL_PTR && ab_op.as.ptr != nullptr);
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.AsyncOperation::InternalDestroy", 1, &ab_op,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            auto* ab_op_nat = bridge.find_native(ab_op.as.ptr);
            PROSCENIA_EXPECT(ab_op_nat != nullptr && ab_op_nat->destroyed);
            std::error_code rm_ec;
            std::filesystem::remove(tmp_bundle, rm_ec);

            bridge.release_all(host);
            PROSCENIA_EXPECT(track.retained == track.released);
            runtime.shutdown();
            host->vtable = track.base;
            s_track = nullptr;
            host->vtable->destroy(host);
        });

    proscenia::test::register_test("script_abi.camera_type_icall_roundtrip", [] {
        const auto* desc = proscenia_mock_backend_descriptor();
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(desc->create_host(&host, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize({}).has_value());

        proscenia_vm_assembly_t asm_core = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        proscenia_vm_class_t cls_tr = 0;
        proscenia_vm_class_t cls_cam = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Camera",
                                                       &cls_cam) == PROSCENIA_SCRIPT_OK);
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        proscenia_vm_object_t go_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        const char* go_name = "MainCamera";
        proscenia_value_t go_args[2]{};
        go_args[0].kind = PROSCENIA_VAL_OBJECT;
        go_args[0].as.obj = go_obj;
        go_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        go_args[1].as.utf8 = {go_name, std::strlen(go_name)};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, go_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::NativeAssetObject* go_nat = nullptr;
        for (const auto& up : bridge.objects()) {
            if (up && up->class_id == 1) go_nat = bridge.find_native_mut(up.get());
        }
        PROSCENIA_EXPECT(go_nat != nullptr && go_nat->transform != nullptr);
        auto* cam_nat = go_nat->transform;
        cam_nat->class_id = 20;

        // Default UnityEngine.CameraType is Game (1).
        proscenia_value_t arg{};
        arg.kind = PROSCENIA_VAL_PTR;
        arg.as.ptr = cam_nat;
        proscenia_value_t out{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Camera::get_cameraType_Injected",
                                                    1, &arg, &out, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(out.kind == PROSCENIA_VAL_I32 && out.as.i32 == 1);

        // set_cameraType_Injected updates and get_cameraType returns the updated value.
        proscenia_value_t set_args[2]{};
        set_args[0] = arg;
        set_args[1].kind = PROSCENIA_VAL_I32;
        set_args[1].as.i32 = 8; // CameraType.VR
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Camera::set_cameraType_Injected",
                                                    2, set_args, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        out = {};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Camera::get_cameraType", 1,
                                                    &arg, &out, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(out.kind == PROSCENIA_VAL_I32 && out.as.i32 == 8);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.cross_version_plain_vs_injected_abi_split", [] {
        const auto* desc = proscenia_mock_backend_descriptor();
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(desc->create_host(&host, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize({}).has_value());

        struct MockPtrState {
            const proscenia_script_host_vtable_t* base = nullptr;
            std::unordered_map<std::string, proscenia_vm_assembly_t> loaded_asms;
            std::unordered_map<proscenia_vm_object_t, void*> cached_ptrs;
            std::unordered_map<proscenia_vm_object_t, void*> m_ptrs;
            proscenia_vm_class_t cls_canvas = 0;
            proscenia_vm_class_t cls_cam = 0;
        };
        static MockPtrState s_state;
        s_state = {};
        const auto* orig_vt = host->vtable;
        s_state.base = orig_vt;
        proscenia_script_host_vtable_t vt_copy = *orig_vt;
        vt_copy.load_assembly_bytes =
            [](proscenia_script_host_t* h, const char* name, const uint8_t* bytes, size_t sz,
               proscenia_vm_assembly_t* out_asm, proscenia_error_buf_t* out_err) {
                if (name) {
                    if (auto it = s_state.loaded_asms.find(name);
                        it != s_state.loaded_asms.end()) {
                        if (out_asm) *out_asm = it->second;
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
                const auto st =
                    s_state.base->load_assembly_bytes(h, name, bytes, sz, out_asm, out_err);
                if (st == PROSCENIA_SCRIPT_OK && name && out_asm) {
                    s_state.loaded_asms.emplace(name, *out_asm);
                }
                return st;
            };
        vt_copy.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                   const char* name, void* ptr) {
            if (!name) return PROSCENIA_SCRIPT_OK;
            if (std::strcmp(name, "m_CachedPtr") == 0) s_state.cached_ptrs[obj] = ptr;
            else if (std::strcmp(name, "m_Ptr") == 0) s_state.m_ptrs[obj] = ptr;
            return PROSCENIA_SCRIPT_OK;
        };
        vt_copy.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                   const char* name, void** out_ptr) {
            if (!out_ptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            *out_ptr = nullptr;
            if (!name) return PROSCENIA_SCRIPT_OK;
            if (std::strcmp(name, "m_CachedPtr") == 0) {
                if (auto it = s_state.cached_ptrs.find(obj); it != s_state.cached_ptrs.end()) {
                    *out_ptr = it->second;
                }
            } else if (std::strcmp(name, "m_Ptr") == 0) {
                if (auto it = s_state.m_ptrs.find(obj); it != s_state.m_ptrs.end()) {
                    *out_ptr = it->second;
                }
            }
            return PROSCENIA_SCRIPT_OK;
        };
        vt_copy.get_gc_handle_intptr = [](proscenia_script_host_t*,
                                          proscenia_vm_gc_handle_t gh, void** out_ptr) {
            if (!out_ptr) return PROSCENIA_SCRIPT_ERR_INVALID_ARG;
            *out_ptr = reinterpret_cast<void*>(static_cast<uintptr_t>(gh));
            return PROSCENIA_SCRIPT_OK;
        };
        vt_copy.create_object_from_type = [](proscenia_script_host_t* h,
                                             proscenia_vm_object_t type_obj,
                                             proscenia_vm_object_t* out_obj,
                                             proscenia_error_buf_t* err) {
            const auto cls = (type_obj == 2u) ? s_state.cls_cam : s_state.cls_canvas;
            return h->vtable->create_object(h, cls, out_obj, err);
        };
        host->vtable = &vt_copy;

        proscenia_vm_assembly_t asm_core = 0;
        proscenia_vm_assembly_t asm_ui = 0;
        proscenia_vm_assembly_t asm_uwr = 0;
        proscenia_vm_assembly_t asm_ab = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.UIModule", nullptr, 0,
                                                           &asm_ui, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(
                             host, "UnityEngine.UnityWebRequestModule", nullptr, 0, &asm_uwr,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(
                             host, "UnityEngine.AssetBundleModule", nullptr, 0, &asm_ab,
                             nullptr) == PROSCENIA_SCRIPT_OK);

        proscenia_vm_class_t cls_go = 0, cls_tr = 0, cls_rt = 0, cls_canvas = 0, cls_mat = 0,
                             cls_cam = 0, cls_ab = 0, cls_uwr_op = 0, cls_ro = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(
                             host, asm_core, "UnityEngine", "RectTransform", &cls_rt) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_ui, "UnityEngine", "Canvas",
                                                       &cls_canvas) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Material",
                                                       &cls_mat) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Camera",
                                                       &cls_cam) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_ab, "UnityEngine", "AssetBundle",
                                                       &cls_ab) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(
                             host, asm_uwr, "UnityEngine.Networking",
                             "UnityWebRequestAsyncOperation", &cls_uwr_op) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "RectOffset",
                                                       &cls_ro) == PROSCENIA_SCRIPT_OK);
        s_state.cls_canvas = cls_canvas;
        s_state.cls_cam = cls_cam;

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());

        auto make_go = [&](const char* name) -> std::pair<proscenia_vm_object_t, proscenia::NativeAssetObject*> {
            proscenia_vm_object_t go_obj = 0;
            PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia_value_t ga[2]{};
            ga[0].kind = PROSCENIA_VAL_OBJECT;
            ga[0].as.obj = go_obj;
            ga[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            ga[1].as.utf8 = {name, std::strlen(name)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, ga,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            void* raw = nullptr;
            (void)host->vtable->get_field_ptr(host, go_obj, "m_CachedPtr", &raw);
            return {go_obj, bridge.find_native_mut(raw)};
        };

        // 1. Canvas::get_rootCanvas (plain -> PROSCENIA_VAL_OBJECT) vs _Injected (PROSCENIA_VAL_PTR).
        auto [root_go_obj, root_go] = make_go("RootCanvasGO");
        auto [child_go_obj, child_go] = make_go("ChildCanvasGO");
        PROSCENIA_EXPECT(root_go != nullptr && root_go->transform != nullptr);
        PROSCENIA_EXPECT(child_go != nullptr && child_go->transform != nullptr);
        root_go->transform->class_id = 224;
        child_go->transform->class_id = 224;
        child_go->transform->parent = root_go->transform;
        root_go->transform->children.push_back(child_go->transform);

        proscenia_value_t add_args[2]{};
        add_args[0].kind = PROSCENIA_VAL_OBJECT;
        add_args[0].as.obj = root_go_obj;
        add_args[1].kind = PROSCENIA_VAL_OBJECT;
        add_args[1].as.obj = 1u; // Canvas
        proscenia_value_t root_c_val{}, child_c_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             add_args, &root_c_val, nullptr) == PROSCENIA_SCRIPT_OK);
        add_args[0].as.obj = child_go_obj;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             add_args, &child_c_val, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(root_c_val.kind == PROSCENIA_VAL_OBJECT &&
                         root_c_val.as.obj != PROSCENIA_VM_HANDLE_NULL);
        PROSCENIA_EXPECT(child_c_val.kind == PROSCENIA_VAL_OBJECT &&
                         child_c_val.as.obj != PROSCENIA_VM_HANDLE_NULL);
        void* rc_raw = nullptr;
        void* cc_raw = nullptr;
        (void)host->vtable->get_field_ptr(host, root_c_val.as.obj, "m_CachedPtr", &rc_raw);
        (void)host->vtable->get_field_ptr(host, child_c_val.as.obj, "m_CachedPtr", &cc_raw);
        auto* root_canvas_nat = bridge.find_native_mut(rc_raw);
        auto* child_canvas_nat = bridge.find_native_mut(cc_raw);
        PROSCENIA_EXPECT(root_canvas_nat != nullptr && child_canvas_nat != nullptr);
        root_canvas_nat->class_id = 223;
        child_canvas_nat->class_id = 223;

        proscenia_value_t root_plain_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Canvas::get_rootCanvas", 1,
                                                    &child_c_val, &root_plain_res, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(root_plain_res.kind == PROSCENIA_VAL_OBJECT &&
                         root_plain_res.as.obj == root_c_val.as.obj);

        proscenia_value_t c_ptr_arg{};
        c_ptr_arg.kind = PROSCENIA_VAL_PTR;
        c_ptr_arg.as.ptr = child_canvas_nat;
        proscenia_value_t root_inj_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Canvas::get_rootCanvas_Injected", 1, &c_ptr_arg,
                             &root_inj_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(root_inj_res.kind == PROSCENIA_VAL_PTR &&
                         root_inj_res.as.ptr ==
                             reinterpret_cast<void*>(
                                 static_cast<uintptr_t>(root_canvas_nat->gc_handle)));

        // 2. DownloadHandlerAssetBundle::GetAssetBundle_Injected & get_assetBundle_Injected
        //    must return PROSCENIA_VAL_PTR (GCHandle IntPtr), while plain returns PROSCENIA_VAL_OBJECT.
        //    Build a minimal valid UnityFS bundle on disk so dh->asset_bundle_gc is non-null.
        auto push_be32 = [](std::vector<uint8_t>& b, uint32_t v) {
            b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
            b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
            b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
            b.push_back(static_cast<uint8_t>(v & 0xFF));
        };
        auto push_be64 = [&](std::vector<uint8_t>& b, uint64_t v) {
            push_be32(b, static_cast<uint32_t>(v >> 32));
            push_be32(b, static_cast<uint32_t>(v & 0xFFFFFFFFu));
        };
        auto push_le32 = [](std::vector<uint8_t>& b, uint32_t v) {
            b.push_back(static_cast<uint8_t>(v & 0xFF));
            b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
            b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
            b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        };
        auto push_cstr = [](std::vector<uint8_t>& b, const char* s) {
            while (*s) b.push_back(static_cast<uint8_t>(*s++));
            b.push_back(0u);
        };
        std::vector<uint8_t> sf_meta;
        push_cstr(sf_meta, "6000.0.48f1");
        push_le32(sf_meta, 5u);
        sf_meta.push_back(0u);
        push_le32(sf_meta, 0u);
        push_le32(sf_meta, 0u);
        push_le32(sf_meta, 0u);
        push_le32(sf_meta, 0u);
        push_cstr(sf_meta, "");
        std::vector<uint8_t> sf_bytes;
        push_be32(sf_bytes, static_cast<uint32_t>(sf_meta.size()));
        push_be32(sf_bytes, 0u);
        push_be32(sf_bytes, 17u);
        push_be32(sf_bytes, 0u);
        sf_bytes.push_back(0u);
        sf_bytes.push_back(0u);
        sf_bytes.push_back(0u);
        sf_bytes.push_back(0u);
        sf_bytes.insert(sf_bytes.end(), sf_meta.begin(), sf_meta.end());
        const uint32_t sf_data_off = static_cast<uint32_t>(sf_bytes.size());
        sf_bytes[4] = static_cast<uint8_t>((sf_data_off >> 24) & 0xFF);
        sf_bytes[5] = static_cast<uint8_t>((sf_data_off >> 16) & 0xFF);
        sf_bytes[6] = static_cast<uint8_t>((sf_data_off >> 8) & 0xFF);
        sf_bytes[7] = static_cast<uint8_t>(sf_data_off & 0xFF);
        sf_bytes[12] = sf_bytes[4];
        sf_bytes[13] = sf_bytes[5];
        sf_bytes[14] = sf_bytes[6];
        sf_bytes[15] = sf_bytes[7];
        std::vector<uint8_t> binfo(16u, 0u);
        push_be32(binfo, 1u);
        push_be32(binfo, static_cast<uint32_t>(sf_bytes.size()));
        push_be32(binfo, static_cast<uint32_t>(sf_bytes.size()));
        binfo.push_back(0u);
        binfo.push_back(0u);
        push_be32(binfo, 1u);
        push_be64(binfo, 0u);
        push_be64(binfo, static_cast<uint64_t>(sf_bytes.size()));
        push_be32(binfo, 4u);
        push_cstr(binfo, "cab-abi-split-test");
        std::vector<uint8_t> bundle_bytes;
        push_cstr(bundle_bytes, "UnityFS");
        push_be32(bundle_bytes, 6u);
        push_cstr(bundle_bytes, "5.x.x");
        push_cstr(bundle_bytes, "6000.0.48f1");
        const size_t btot_pos = bundle_bytes.size();
        push_be64(bundle_bytes, 0u);
        push_be32(bundle_bytes, static_cast<uint32_t>(binfo.size()));
        push_be32(bundle_bytes, static_cast<uint32_t>(binfo.size()));
        push_be32(bundle_bytes, 0x40u);
        bundle_bytes.insert(bundle_bytes.end(), binfo.begin(), binfo.end());
        bundle_bytes.insert(bundle_bytes.end(), sf_bytes.begin(), sf_bytes.end());
        const uint64_t btot = static_cast<uint64_t>(bundle_bytes.size());
        for (int i = 0; i < 8; ++i) {
            bundle_bytes[btot_pos + static_cast<size_t>(i)] =
                static_cast<uint8_t>((btot >> ((7 - i) * 8)) & 0xFFu);
        }
        const auto tmp_dh_bundle =
            std::filesystem::temp_directory_path() / "proscenia_dh_abi_split_test.bundle";
        {
            std::ofstream ofs(tmp_dh_bundle, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char*>(bundle_bytes.data()),
                      static_cast<std::streamsize>(bundle_bytes.size()));
        }
        const std::string dh_url = "file://" + tmp_dh_bundle.string();
        proscenia_value_t dh_args[3]{};
        dh_args[0].kind = PROSCENIA_VAL_OBJECT;
        dh_args[0].as.obj = PROSCENIA_VM_HANDLE_NULL;
        dh_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        dh_args[1].as.utf8 = {dh_url.c_str(), dh_url.size()};
        dh_args[2].kind = PROSCENIA_VAL_U32;
        dh_args[2].as.u32 = 0u;
        proscenia_value_t dh_ptr{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Networking.DownloadHandlerAssetBundle::Create", 3,
                             dh_args, &dh_ptr, nullptr) == PROSCENIA_SCRIPT_OK);

        // 3. UnityWebRequest::BeginWebRequest (plain -> PROSCENIA_VAL_OBJECT) vs _Injected (PTR),
        //    also exercising DownloadHandlerAssetBundle completion.
        proscenia_value_t uwr_ptr{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Networking.UnityWebRequest::Create", 0, nullptr,
                             &uwr_ptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_value_t set_dh_args[2]{uwr_ptr, dh_ptr};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Networking.UnityWebRequest::SetDownloadHandler", 2,
                             set_dh_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_value_t begin_plain{}, begin_inj{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Networking.UnityWebRequest::BeginWebRequest", 1,
                             &uwr_ptr, &begin_plain, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(begin_plain.kind == PROSCENIA_VAL_OBJECT &&
                         begin_plain.as.obj != PROSCENIA_VM_HANDLE_NULL);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host,
                             "UnityEngine.Networking.UnityWebRequest::BeginWebRequest_Injected", 1,
                             &uwr_ptr, &begin_inj, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(begin_inj.kind == PROSCENIA_VAL_PTR && begin_inj.as.ptr != nullptr);

        proscenia_value_t dh_ab_plain{}, dh_ab_inj{}, dh_get_ab_inj{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host,
                             "UnityEngine.Networking.DownloadHandlerAssetBundle::GetAssetBundle", 1,
                             &dh_ptr, &dh_ab_plain, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(dh_ab_plain.kind == PROSCENIA_VAL_OBJECT &&
                         dh_ab_plain.as.obj != PROSCENIA_VM_HANDLE_NULL);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host,
                             "UnityEngine.Networking.DownloadHandlerAssetBundle::"
                             "GetAssetBundle_Injected",
                             1, &dh_ptr, &dh_ab_inj, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(dh_ab_inj.kind == PROSCENIA_VAL_PTR && dh_ab_inj.as.ptr != nullptr);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host,
                             "UnityEngine.Networking.DownloadHandlerAssetBundle::"
                             "get_assetBundle_Injected",
                             1, &dh_ptr, &dh_get_ab_inj, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(dh_get_ab_inj.kind == PROSCENIA_VAL_PTR &&
                         dh_get_ab_inj.as.ptr == dh_ab_inj.as.ptr);
        std::error_code dh_rm_ec;
        std::filesystem::remove(tmp_dh_bundle, dh_rm_ec);

        // 4. RectTransformUtility::PointInRectangle with PROSCENIA_VAL_OBJECT & PROSCENIA_VAL_VEC2.
        auto [hit_go_obj, hit_go] = make_go("HitButtonGO");
        PROSCENIA_EXPECT(hit_go != nullptr && hit_go->transform != nullptr);
        auto* rt_nat = hit_go->transform;
        rt_nat->class_id = 224;
        rt_nat->anchor_min = proscenia::Vec2{0.0f, 0.0f};
        rt_nat->anchor_max = proscenia::Vec2{1.0f, 1.0f};
        rt_nat->size_delta = proscenia::Vec2{0.0f, 0.0f};
        rt_nat->pivot = proscenia::Vec2{0.5f, 0.5f};
        proscenia_value_t hit_go_arg{};
        hit_go_arg.kind = PROSCENIA_VAL_OBJECT;
        hit_go_arg.as.obj = hit_go_obj;
        proscenia_value_t rt_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.GameObject::get_transform",
                                                    1, &hit_go_arg, &rt_val, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(rt_val.kind == PROSCENIA_VAL_OBJECT &&
                         rt_val.as.obj != PROSCENIA_VM_HANDLE_NULL);

        proscenia_value_t hit_args[3]{};
        hit_args[0].kind = PROSCENIA_VAL_VEC2;
        hit_args[0].as.v2 = {640.0f, 360.0f};
        hit_args[1] = rt_val;
        hit_args[2].kind = PROSCENIA_VAL_OBJECT;
        hit_args[2].as.obj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_value_t hit_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.RectTransformUtility::PointInRectangle", 3,
                             hit_args, &hit_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(hit_res.kind == PROSCENIA_VAL_BOOL && hit_res.as.b == 1);

        hit_args[0].as.v2 = {5000.0f, 5000.0f};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.RectTransformUtility::PointInRectangle", 3,
                             hit_args, &hit_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(hit_res.kind == PROSCENIA_VAL_BOOL && hit_res.as.b == 0);

        // 5. Material::SetFloatImpl / GetFloatImpl / SetColorImpl / GetColorImpl / HasProperty
        //    with PROSCENIA_VAL_OBJECT `this` (Unity 2018.2 plain ABI).
        proscenia_vm_object_t mat_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_mat, &mat_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t mat_create_arg{};
        mat_create_arg.kind = PROSCENIA_VAL_OBJECT;
        mat_create_arg.as.obj = mat_obj;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::CreateWithShader",
                                                    1, &mat_create_arg, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        const char* prop_name = "_Alpha";
        proscenia_value_t prop_arg{};
        prop_arg.kind = PROSCENIA_VAL_UTF8_VIEW;
        prop_arg.as.utf8 = {prop_name, std::strlen(prop_name)};
        proscenia_value_t prop_id{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Shader::PropertyToID", 1,
                                                    &prop_arg, &prop_id, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(prop_id.kind == PROSCENIA_VAL_I32 && prop_id.as.i32 > 0);

        proscenia_value_t sf_args[3]{};
        sf_args[0].kind = PROSCENIA_VAL_OBJECT;
        sf_args[0].as.obj = mat_obj;
        sf_args[1] = prop_id;
        sf_args[2].kind = PROSCENIA_VAL_F32;
        sf_args[2].as.f32 = 0.75f;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::SetFloatImpl", 3,
                                                    sf_args, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t gf_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::GetFloatImpl", 2,
                                                    sf_args, &gf_res, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(gf_res.kind == PROSCENIA_VAL_F32);
        PROSCENIA_EXPECT_NEAR(gf_res.as.f32, 0.75f, 1e-5f);

        proscenia_value_t hp_args[2]{sf_args[0], prop_id};
        proscenia_value_t hp_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::HasProperty", 2,
                                                    hp_args, &hp_res, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(hp_res.kind == PROSCENIA_VAL_BOOL && hp_res.as.b == 1);

        proscenia_value_t sc_args[3]{sf_args[0], prop_id, {}};
        sc_args[2].kind = PROSCENIA_VAL_VEC4;
        sc_args[2].as.v4 = {0.1f, 0.2f, 0.3f, 0.4f};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::SetColorImpl", 3,
                                                    sc_args, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t gc_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::GetColorImpl", 2,
                                                    sc_args, &gc_res, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(gc_res.kind == PROSCENIA_VAL_VEC4);
        PROSCENIA_EXPECT_NEAR(gc_res.as.v4.y, 0.2f, 1e-5f);

        // 5b. Material::GetTextureScaleAndOffsetImpl[_Injected] default (1,1,0,0) and after set.
        proscenia_value_t st_def{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Material::GetTextureScaleAndOffsetImpl", 2,
                             hp_args, &st_def, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(st_def.kind == PROSCENIA_VAL_VEC4);
        PROSCENIA_EXPECT_NEAR(st_def.as.v4.x, 1.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_def.as.v4.y, 1.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_def.as.v4.z, 0.0f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_def.as.v4.w, 0.0f, 1e-5f);

        proscenia_value_t set_sc_args[3]{sf_args[0], prop_id, {}};
        set_sc_args[2].kind = PROSCENIA_VAL_VEC2;
        set_sc_args[2].as.v2 = {0.25f, 0.5f};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::SetTextureScaleImpl",
                                                    3, set_sc_args, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t set_of_args[3]{sf_args[0], prop_id, {}};
        set_of_args[2].kind = PROSCENIA_VAL_VEC2;
        set_of_args[2].as.v2 = {0.75f, 0.125f};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::SetTextureOffsetImpl",
                                                    3, set_of_args, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);

        proscenia_value_t st_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Material::GetTextureScaleAndOffsetImpl", 2,
                             hp_args, &st_res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(st_res.kind == PROSCENIA_VAL_VEC4);
        PROSCENIA_EXPECT_NEAR(st_res.as.v4.x, 0.25f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_res.as.v4.y, 0.5f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_res.as.v4.z, 0.75f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_res.as.v4.w, 0.125f, 1e-5f);

        float st_out[4]{};
        proscenia_value_t st_inj_args[3]{sf_args[0], prop_id, {}};
        st_inj_args[2].kind = PROSCENIA_VAL_PTR;
        st_inj_args[2].as.ptr = st_out;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Material::GetTextureScaleAndOffsetImpl_Injected", 3,
                             st_inj_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(st_out[0], 0.25f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_out[1], 0.5f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_out[2], 0.75f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(st_out[3], 0.125f, 1e-5f);

        proscenia_value_t off_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::GetTextureOffsetImpl",
                                                    2, hp_args, &off_res, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(off_res.kind == PROSCENIA_VAL_VEC2);
        PROSCENIA_EXPECT_NEAR(off_res.as.v2.x, 0.75f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(off_res.as.v2.y, 0.125f, 1e-5f);

        proscenia_value_t scl_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Material::GetTextureScaleImpl",
                                                    2, hp_args, &scl_res, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(scl_res.kind == PROSCENIA_VAL_VEC2);
        PROSCENIA_EXPECT_NEAR(scl_res.as.v2.x, 0.25f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(scl_res.as.v2.y, 0.5f, 1e-5f);

        // 6. Camera::set_backgroundColor / get_backgroundColor with PROSCENIA_VAL_VEC4 & out_res.
        auto [cam_go_obj, cam_go] = make_go("MainCamera");
        PROSCENIA_EXPECT(cam_go != nullptr);
        add_args[0].as.obj = cam_go_obj;
        add_args[1].as.obj = 2u; // Camera
        proscenia_value_t cam_val{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_AddComponentWithType", 2,
                             add_args, &cam_val, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(cam_val.kind == PROSCENIA_VAL_OBJECT &&
                         cam_val.as.obj != PROSCENIA_VM_HANDLE_NULL);
        proscenia_value_t bg_args[2]{};
        bg_args[0] = cam_val;
        bg_args[1].kind = PROSCENIA_VAL_VEC4;
        bg_args[1].as.v4 = {0.25f, 0.5f, 0.75f, 1.0f};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Camera::set_backgroundColor",
                                                    2, bg_args, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t bg_res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Camera::get_backgroundColor",
                                                    1, &bg_args[0], &bg_res, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(bg_res.kind == PROSCENIA_VAL_VEC4);
        PROSCENIA_EXPECT_NEAR(bg_res.as.v4.z, 0.75f, 1e-5f);

        // 7. RectOffset plain get_left/set_left via m_Ptr on PROSCENIA_VAL_OBJECT.
        proscenia_vm_object_t ro_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_ro, &ro_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t ro_ptr{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectOffset::InternalCreate",
                                                    0, nullptr, &ro_ptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(ro_ptr.kind == PROSCENIA_VAL_PTR && ro_ptr.as.ptr != nullptr);
        PROSCENIA_EXPECT(host->vtable->set_field_ptr(host, ro_obj, "m_Ptr", ro_ptr.as.ptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t ro_set[2]{};
        ro_set[0].kind = PROSCENIA_VAL_OBJECT;
        ro_set[0].as.obj = ro_obj;
        ro_set[1].kind = PROSCENIA_VAL_I32;
        ro_set[1].as.i32 = 16;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectOffset::set_left", 2,
                                                    ro_set, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t ro_get{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectOffset::get_left", 1,
                                                    &ro_set[0], &ro_get, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(ro_get.kind == PROSCENIA_VAL_I32 && ro_get.as.i32 == 16);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.RectOffset::InternalDestroy",
                                                    1, &ro_ptr, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.quaternion_light_and_playable_director", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t asm_core = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core,
                                                           nullptr) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        proscenia_vm_class_t cls_tr = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, asm_core, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);

        static std::unordered_map<proscenia_vm_object_t, void*> s_ptrs;
        s_ptrs.clear();
        const auto* orig_vt = host->vtable;
        proscenia_script_host_vtable_t vt = *orig_vt;
        vt.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj, const char*,
                              void* val) -> proscenia_script_status_t {
            s_ptrs[obj] = val;
            return PROSCENIA_SCRIPT_OK;
        };
        vt.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj, const char*,
                              void** out_val) -> proscenia_script_status_t {
            auto it = s_ptrs.find(obj);
            if (out_val) *out_val = (it != s_ptrs.end()) ? it->second : nullptr;
            return PROSCENIA_SCRIPT_OK;
        };
        host->vtable = &vt;

        proscenia::AssetDatabase db(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &db, asm_core).has_value());

        auto make_nat = [&](const char* name, int32_t class_id) -> proscenia::NativeAssetObject* {
            proscenia_vm_object_t go_obj = 0;
            PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia_value_t args[2]{};
            args[0].kind = PROSCENIA_VAL_OBJECT;
            args[0].as.obj = go_obj;
            args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            args[1].as.utf8 = {name, std::strlen(name)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, args,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            void* raw = nullptr;
            (void)host->vtable->get_field_ptr(host, go_obj, "m_CachedPtr", &raw);
            auto* nat = bridge.find_native_mut(raw);
            if (nat) nat->class_id = class_id;
            return nat;
        };

        // 1. Quaternion::LerpUnclamped_Injected, Slerp_Injected, AngleAxis_Injected.
        proscenia::Quat qa{0.0f, 0.0f, 0.0f, 1.0f};
        proscenia::Quat qb{0.0f, 0.70710678f, 0.0f, 0.70710678f}; // +90 deg around Y
        proscenia::Quat qout{};
        proscenia_value_t lerp_args[4]{};
        lerp_args[0].kind = PROSCENIA_VAL_PTR; lerp_args[0].as.ptr = &qa;
        lerp_args[1].kind = PROSCENIA_VAL_PTR; lerp_args[1].as.ptr = &qb;
        lerp_args[2].kind = PROSCENIA_VAL_F32; lerp_args[2].as.f32 = 0.5f;
        lerp_args[3].kind = PROSCENIA_VAL_PTR; lerp_args[3].as.ptr = &qout;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Quaternion::LerpUnclamped_Injected", 4, lerp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(qout.y, 0.3826834f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(qout.w, 0.9238795f, 1e-4f);

        qout = {};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Quaternion::Slerp_Injected", 4, lerp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(qout.y, 0.3826834f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(qout.w, 0.9238795f, 1e-4f);

        proscenia::Vec3 axis_y{0.0f, 1.0f, 0.0f};
        proscenia_value_t aa_args[3]{};
        aa_args[0].kind = PROSCENIA_VAL_F32; aa_args[0].as.f32 = 90.0f;
        aa_args[1].kind = PROSCENIA_VAL_PTR; aa_args[1].as.ptr = &axis_y;
        aa_args[2].kind = PROSCENIA_VAL_PTR; aa_args[2].as.ptr = &qout;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Quaternion::AngleAxis_Injected", 3, aa_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(qout.y, 0.70710678f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(qout.w, 0.70710678f, 1e-4f);

        // 2. Light::set_color_Injected / get_color_Injected.
        auto* light_nat = make_nat("CourtLight", 108);
        PROSCENIA_EXPECT(light_nat != nullptr);
        proscenia::Color want_col{0.9f, 0.6f, 0.3f, 1.0f};
        proscenia_value_t lc_args[2]{};
        lc_args[0].kind = PROSCENIA_VAL_PTR; lc_args[0].as.ptr = light_nat;
        lc_args[1].kind = PROSCENIA_VAL_PTR; lc_args[1].as.ptr = &want_col;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Light::set_color_Injected",
                                                    2, lc_args, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Color got_col{};
        lc_args[1].as.ptr = &got_col;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Light::get_color_Injected",
                                                    2, lc_args, nullptr, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(got_col.r, 0.9f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(got_col.g, 0.6f, 1e-5f);
        PROSCENIA_EXPECT_NEAR(got_col.b, 0.3f, 1e-5f);

        // 3. PlayableDirector::GetGraphHandle_Injected + Play + PlayableGraph/Handle + tick stop.
        auto* pd_nat = make_nat("TrialBannerPD", 320);
        PROSCENIA_EXPECT(pd_nat != nullptr);
        pd_nat->pd_duration = 0.05;
        struct GraphMem { void* handle; uint32_t version; uint32_t pad; } graph{};
        proscenia_value_t gh_args[2]{};
        gh_args[0].kind = PROSCENIA_VAL_PTR; gh_args[0].as.ptr = pd_nat;
        gh_args[1].kind = PROSCENIA_VAL_PTR; gh_args[1].as.ptr = &graph;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Playables.PlayableDirector::GetGraphHandle_Injected",
                             2, gh_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(graph.handle == pd_nat && graph.version >= 1u);

        proscenia_value_t g_arg{};
        g_arg.kind = PROSCENIA_VAL_PTR; g_arg.as.ptr = &graph;
        proscenia_value_t res{};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Playables.PlayableGraph::IsValid_Injected", 1,
                             &g_arg, &res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.kind == PROSCENIA_VAL_BOOL && res.as.b == 1);

        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Playables.PlayableDirector::Play_Injected", 1,
                             &gh_args[0], nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Playables.PlayableDirector::GetPlayState_Injected",
                             1, &gh_args[0], &res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.kind == PROSCENIA_VAL_I32 && res.as.i32 == 1);

        for (int f = 0; f < 6; ++f) {
            bridge.tick_behaviour_update(host);
        }
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Playables.PlayableDirector::GetPlayState_Injected",
                             1, &gh_args[0], &res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.kind == PROSCENIA_VAL_I32 && res.as.i32 == 0);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Playables.PlayableGraph::IsDone_Injected", 1,
                             &g_arg, &res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.kind == PROSCENIA_VAL_BOOL && res.as.b == 1);

        // 4. ScreenSpaceCamera Canvas world-unit scale (2 * ortho / logical_h) for Transform.position.
        bridge.set_screen_size(1280, 720);
        auto* cam_go = make_nat("MainCamera", 1);
        auto* cam_nat = make_nat("MainCamera", 20);
        cam_nat->owner_go = cam_go;
        cam_nat->cam_ortho = true;
        cam_nat->cam_ortho_size = 7.2f;
        cam_go->components.push_back(cam_nat);

        auto* cv_go = make_nat("DebatePrinter", 1);
        auto* cv_rt = make_nat("DebatePrinter", 224);
        auto* cv_nat = make_nat("DebatePrinter", 223);
        auto* cv_sc = make_nat("DebatePrinterScaler", 114);
        cv_rt->owner_go = cv_go;
        cv_go->transform = cv_rt;
        cv_nat->owner_go = cv_go;
        cv_nat->canvas_render_mode = 1; // ScreenSpaceCamera
        cv_nat->canvas_world_camera = cam_nat;
        cv_sc->owner_go = cv_go;
        cv_sc->canvas_scale_mode = 1;  // ScaleWithScreenSize
        cv_sc->canvas_ref_resolution = proscenia::Vec2{2560.0f, 1440.0f};
        cv_sc->canvas_match_wh = 0.5f;
        cv_go->components.push_back(cv_rt);
        cv_go->components.push_back(cv_nat);
        cv_go->components.push_back(cv_sc);

        auto* content_go = make_nat("Content", 1);
        auto* content_rt = make_nat("Content", 224);
        content_rt->owner_go = content_go;
        content_rt->parent = cv_rt;
        content_rt->anchor_min = proscenia::Vec2{0.5f, 0.5f};
        content_rt->anchor_max = proscenia::Vec2{0.5f, 0.5f};
        content_rt->pivot = proscenia::Vec2{0.5f, 0.5f};
        content_go->transform = content_rt;
        cv_rt->children.push_back(content_rt);

        proscenia::Vec3 wpos{5.0f, 0.0f, 0.0f};
        proscenia_value_t sp_args[2]{};
        sp_args[0].kind = PROSCENIA_VAL_PTR; sp_args[0].as.ptr = content_rt;
        sp_args[1].kind = PROSCENIA_VAL_PTR; sp_args[1].as.ptr = &wpos;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::set_position_Injected", 2, sp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(content_rt->anchored_position.x, 500.0f, 0.5f);
        PROSCENIA_EXPECT_NEAR(content_rt->anchored_position.y, 0.0f, 0.5f);

        // 5. CanvasRenderer::SetMesh_Injected + Clear_Injected round-trip.
        auto* cr_nat = make_nat("MaskCR", 222);
        auto* mesh_nat = make_nat("WorkerMesh", 43);
        proscenia_value_t sm_args[2]{};
        sm_args[0].kind = PROSCENIA_VAL_PTR; sm_args[0].as.ptr = cr_nat;
        sm_args[1].kind = PROSCENIA_VAL_PTR; sm_args[1].as.ptr = mesh_nat;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.CanvasRenderer::SetMesh_Injected", 2, sm_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.CanvasRenderer::Clear_Injected", 1, &sm_args[0],
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test(
        "script_abi.playable_director_timeline_animation_and_activation", [] {
            proscenia_script_host_t* host = nullptr;
            PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia::Runtime runtime(host);
            PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

            proscenia_vm_assembly_t asm_core = 0, asm_tl = 0, asm_ui = 0, asm_game = 0;
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule",
                                                               nullptr, 0, &asm_core, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "Unity.Timeline", nullptr, 0,
                                                               &asm_tl, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.UI", nullptr, 0,
                                                               &asm_ui, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "Assembly-CSharp", nullptr, 0,
                                                               &asm_game, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            runtime.register_loaded_assembly("UnityEngine.CoreModule", asm_core);
            runtime.register_loaded_assembly("Unity.Timeline", asm_tl);
            runtime.register_loaded_assembly("UnityEngine.UI", asm_ui);
            runtime.register_loaded_assembly("Assembly-CSharp", asm_game);

            auto reg_cls = [&](proscenia_vm_assembly_t a, const char* ns, const char* name) {
                proscenia_vm_class_t c = 0;
                PROSCENIA_EXPECT(proscenia_mock_register_class(host, a, ns, name, &c) ==
                                 PROSCENIA_SCRIPT_OK);
                return c;
            };
            (void)reg_cls(asm_core, "UnityEngine", "GameObject");
            (void)reg_cls(asm_core, "UnityEngine", "Transform");
            (void)reg_cls(asm_core, "UnityEngine", "RectTransform");
            (void)reg_cls(asm_core, "UnityEngine", "Component");
            (void)reg_cls(asm_core, "UnityEngine", "Canvas");
            (void)reg_cls(asm_core, "UnityEngine", "CanvasGroup");
            (void)reg_cls(asm_core, "UnityEngine", "Animator");
            (void)reg_cls(asm_core, "UnityEngine", "AnimationClip");
            (void)reg_cls(asm_core, "UnityEngine.Playables", "PlayableDirector");

            const auto cls_color = reg_cls(asm_core, "UnityEngine", "Color");
            const auto cls_image = reg_cls(asm_ui, "UnityEngine.UI", "Image");
            const auto cls_tl_asset = reg_cls(asm_tl, "UnityEngine.Timeline", "TimelineAsset");
            const auto cls_group_tr = reg_cls(asm_tl, "UnityEngine.Timeline", "GroupTrack");
            const auto cls_anim_tr = reg_cls(asm_tl, "UnityEngine.Timeline", "AnimationTrack");
            const auto cls_act_tr = reg_cls(asm_tl, "UnityEngine.Timeline", "ActivationTrack");
            const auto cls_tl_clip = reg_cls(asm_tl, "UnityEngine.Timeline", "TimelineClip");
            const auto cls_apa = reg_cls(asm_tl, "UnityEngine.Timeline", "AnimationPlayableAsset");
            const auto cls_loc_img = reg_cls(asm_game, "WitchTrials.Views", "LocalizeImage");

            auto reg_fld = [&](proscenia_vm_class_t c, const char* nm, proscenia_field_kind_t k,
                               proscenia_field_kind_t ek = PROSCENIA_FIELD_UNSUPPORTED,
                               uint32_t sz = 4) {
                uint32_t fid = 0;
                PROSCENIA_EXPECT(proscenia_mock_register_field(host, c, nm, k, ek, sz, &fid) ==
                                 PROSCENIA_SCRIPT_OK);
                return fid;
            };
            reg_fld(cls_color, "r", PROSCENIA_FIELD_F32);
            reg_fld(cls_color, "g", PROSCENIA_FIELD_F32);
            reg_fld(cls_color, "b", PROSCENIA_FIELD_F32);
            reg_fld(cls_color, "a", PROSCENIA_FIELD_F32);
            reg_fld(cls_image, "m_Color", PROSCENIA_FIELD_SERIALIZABLE_VALUE,
                    PROSCENIA_FIELD_UNSUPPORTED, 16);

            reg_fld(cls_tl_asset, "m_Tracks", PROSCENIA_FIELD_LIST, PROSCENIA_FIELD_UNITY_OBJECT);
            reg_fld(cls_tl_asset, "m_FixedDuration", PROSCENIA_FIELD_F64,
                    PROSCENIA_FIELD_UNSUPPORTED, 8);
            reg_fld(cls_tl_asset, "m_DurationMode", PROSCENIA_FIELD_I32);

            reg_fld(cls_group_tr, "m_Muted", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_group_tr, "m_Children", PROSCENIA_FIELD_LIST, PROSCENIA_FIELD_UNITY_OBJECT);

            reg_fld(cls_anim_tr, "m_Muted", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_anim_tr, "m_Clips", PROSCENIA_FIELD_LIST,
                    PROSCENIA_FIELD_SERIALIZABLE_CLASS);
            reg_fld(cls_anim_tr, "m_InfiniteClip", PROSCENIA_FIELD_UNITY_OBJECT);

            reg_fld(cls_act_tr, "m_Muted", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_act_tr, "m_Clips", PROSCENIA_FIELD_LIST,
                    PROSCENIA_FIELD_SERIALIZABLE_CLASS);
            reg_fld(cls_act_tr, "m_PostPlaybackState", PROSCENIA_FIELD_I32);

            reg_fld(cls_tl_clip, "m_Start", PROSCENIA_FIELD_F64, PROSCENIA_FIELD_UNSUPPORTED, 8);
            reg_fld(cls_tl_clip, "m_ClipIn", PROSCENIA_FIELD_F64, PROSCENIA_FIELD_UNSUPPORTED, 8);
            reg_fld(cls_tl_clip, "m_Asset", PROSCENIA_FIELD_UNITY_OBJECT);
            reg_fld(cls_tl_clip, "m_Duration", PROSCENIA_FIELD_F64, PROSCENIA_FIELD_UNSUPPORTED, 8);
            reg_fld(cls_tl_clip, "m_TimeScale", PROSCENIA_FIELD_F64, PROSCENIA_FIELD_UNSUPPORTED,
                    8);
            reg_fld(cls_tl_clip, "m_PreExtrapolationMode", PROSCENIA_FIELD_I32);
            reg_fld(cls_tl_clip, "m_PostExtrapolationMode", PROSCENIA_FIELD_I32);

            reg_fld(cls_apa, "m_Clip", PROSCENIA_FIELD_UNITY_OBJECT);
            reg_fld(cls_apa, "m_Loop", PROSCENIA_FIELD_I32);

            const uint32_t loc_img_fld = reg_fld(cls_loc_img, "targetImage",
                                                 PROSCENIA_FIELD_UNITY_OBJECT);
            struct LocDestroyCheck {
                proscenia_script_host_t* host = nullptr;
                uint32_t img_fld = 0;
                bool on_disable_called = false;
                bool sibling_img_alive_during_on_disable = false;
            } loc_chk{host, loc_img_fld, false, false};
            proscenia_vm_method_t m_loc_dis = 0;
            PROSCENIA_EXPECT(
                proscenia_mock_register_method(
                    host, cls_loc_img, "OnDisable", 0,
                    [](proscenia_script_host_t* h, proscenia_vm_object_t inst, uint32_t,
                       const proscenia_value_t*, proscenia_value_t*, void* ud) {
                        auto* c = static_cast<LocDestroyCheck*>(ud);
                        c->on_disable_called = true;
                        proscenia_vm_object_t img_obj = PROSCENIA_VM_HANDLE_NULL;
                        size_t sz = 0;
                        if (proscenia_mock_get_field_bytes(h, inst, c->img_fld, &img_obj,
                                                           sizeof(img_obj), &sz) ==
                                PROSCENIA_SCRIPT_OK &&
                            img_obj != PROSCENIA_VM_HANDLE_NULL) {
                            void* cached = nullptr;
                            if (h->vtable->get_field_ptr(h, img_obj, "m_CachedPtr", &cached) ==
                                    PROSCENIA_SCRIPT_OK &&
                                cached != nullptr) {
                                c->sibling_img_alive_during_on_disable = true;
                            }
                        }
                        return PROSCENIA_SCRIPT_OK;
                    },
                    &loc_chk, &m_loc_dis) == PROSCENIA_SCRIPT_OK);

            // Wrap vtable to supply value_class on m_Color and m_Clips, plus set_field_list_or_array
            // and assembly lookup by name for mock_script_backend.
            const auto* orig_vt = host->vtable;
            static const proscenia_script_host_vtable_t* s_orig_vt = nullptr;
            static proscenia_vm_class_t s_cls_color = 0;
            static proscenia_vm_class_t s_cls_tl_clip = 0;
            static std::unordered_map<std::string, proscenia_vm_assembly_t>* s_asm_map = nullptr;
            static std::unordered_map<proscenia_vm_object_t, void*>* s_cached_ptrs = nullptr;
            std::unordered_map<std::string, proscenia_vm_assembly_t> asm_map{
                {"UnityEngine.CoreModule", asm_core},
                {"UnityEngine.UIModule", asm_core},
                {"UnityEngine.AnimationModule", asm_core},
                {"UnityEngine.DirectorModule", asm_core},
                {"Unity.Timeline", asm_tl},
                {"UnityEngine.UI", asm_ui},
                {"Assembly-CSharp", asm_game},
            };
            std::unordered_map<proscenia_vm_object_t, void*> cached_ptrs;
            s_orig_vt = orig_vt;
            s_cls_color = cls_color;
            s_cls_tl_clip = cls_tl_clip;
            s_asm_map = &asm_map;
            s_cached_ptrs = &cached_ptrs;
            proscenia_script_host_vtable_t wrapped_vt = *orig_vt;
            wrapped_vt.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                          const char* field_name,
                                          void* ptr_val) -> proscenia_script_status_t {
                if (s_cached_ptrs && field_name && std::strcmp(field_name, "m_CachedPtr") == 0) {
                    (*s_cached_ptrs)[obj] = ptr_val;
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            wrapped_vt.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                          const char* field_name,
                                          void** out_ptr) -> proscenia_script_status_t {
                if (s_cached_ptrs && field_name && std::strcmp(field_name, "m_CachedPtr") == 0 &&
                    out_ptr) {
                    auto it = s_cached_ptrs->find(obj);
                    *out_ptr = (it != s_cached_ptrs->end()) ? it->second : nullptr;
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            wrapped_vt.load_assembly_bytes =
                [](proscenia_script_host_t* h, const char* asm_name, const uint8_t* bytes,
                   size_t sz, proscenia_vm_assembly_t* out_asm,
                   proscenia_error_buf_t* err) -> proscenia_script_status_t {
                if (asm_name && s_asm_map) {
                    if (auto it = s_asm_map->find(asm_name); it != s_asm_map->end()) {
                        if (out_asm) *out_asm = it->second;
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
                return s_orig_vt->load_assembly_bytes(h, asm_name, bytes, sz, out_asm, err);
            };
            wrapped_vt.get_serializable_fields =
                [](proscenia_script_host_t* h, proscenia_vm_class_t klass,
                   proscenia_field_desc_t* out_fields, size_t max_fields,
                   size_t* out_count) -> proscenia_script_status_t {
                const auto st =
                    s_orig_vt->get_serializable_fields(h, klass, out_fields, max_fields, out_count);
                if (st == PROSCENIA_SCRIPT_OK && out_fields && out_count) {
                    const size_t n = std::min(max_fields, *out_count);
                    for (size_t i = 0; i < n; ++i) {
                        if (!out_fields[i].name) continue;
                        if (std::strcmp(out_fields[i].name, "m_Color") == 0) {
                            out_fields[i].value_class = s_cls_color;
                        } else if (std::strcmp(out_fields[i].name, "m_Clips") == 0) {
                            out_fields[i].value_class = s_cls_tl_clip;
                        }
                    }
                }
                return st;
            };
            wrapped_vt.set_field_list_or_array =
                [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                   proscenia_field_kind_t, proscenia_vm_class_t, proscenia_field_kind_t,
                   const proscenia_value_t*, size_t) -> proscenia_script_status_t {
                return PROSCENIA_SCRIPT_OK;
            };
            host->vtable = &wrapped_vt;

            // Build a synthetic Unity 6000 SerializedFile v22 ("level0") containing a full
            // PlayableDirector + TimelineAsset + AnimationTrack + GroupTrack(InfiniteClip +
            // ActivationTrack) + UI RectTransform/CanvasGroup/Image/LocalizeImage hierarchy.
            auto pu8 = [](std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); };
            auto pu16 = [](std::vector<uint8_t>& b, uint16_t v) {
                b.push_back(static_cast<uint8_t>(v & 0xFFu));
                b.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            };
            auto pu32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto pi32 = [&](std::vector<uint8_t>& b, int32_t v) { pu32(b, static_cast<uint32_t>(v)); };
            auto pu64 = [](std::vector<uint8_t>& b, uint64_t v) {
                for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto pi64 = [&](std::vector<uint8_t>& b, int64_t v) { pu64(b, static_cast<uint64_t>(v)); };
            auto pf32 = [&](std::vector<uint8_t>& b, float v) {
                uint32_t raw = 0; std::memcpy(&raw, &v, 4); pu32(b, raw);
            };
            auto pf64 = [&](std::vector<uint8_t>& b, double v) {
                uint64_t raw = 0; std::memcpy(&raw, &v, 8); pu64(b, raw);
            };
            auto pbe32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 3; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto pbe64 = [](std::vector<uint8_t>& b, uint64_t v) {
                for (int i = 7; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto pstr = [&](std::vector<uint8_t>& b, const std::string& s) {
                pu32(b, static_cast<uint32_t>(s.size()));
                for (char ch : s) b.push_back(static_cast<uint8_t>(ch));
                while ((b.size() % 4u) != 0u) b.push_back(0u);
            };
            auto pcstr = [](std::vector<uint8_t>& b, const std::string& s) {
                for (char ch : s) b.push_back(static_cast<uint8_t>(ch));
                b.push_back(0u);
            };
            auto ppptr = [&](std::vector<uint8_t>& b, int32_t fid, int64_t pid) {
                pi32(b, fid); pi64(b, pid);
            };
            auto pzeros = [](std::vector<uint8_t>& b, size_t n) {
                for (size_t i = 0; i < n; ++i) b.push_back(0u);
            };
            auto crc32 = [](std::string_view s) {
                uint32_t c = 0xFFFFFFFFu;
                for (char ch : s) {
                    c ^= static_cast<unsigned char>(ch);
                    for (int i = 0; i < 8; ++i) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
                }
                return ~c;
            };

            struct SfObj { int64_t pid; int32_t cid; std::vector<uint8_t> payload; };
            std::vector<SfObj> objs;
            auto make_ms = [&](int64_t pid, const char* cls_nm, const char* ns_nm, const char* asm_nm) {
                std::vector<uint8_t> p;
                pstr(p, cls_nm);
                pi32(p, 0);     // m_ExecutionOrder
                pzeros(p, 16u); // m_PropertiesHash (Unity 5+)
                pstr(p, cls_nm);
                pstr(p, ns_nm);
                pstr(p, asm_nm);
                objs.push_back({pid, 115, std::move(p)});
            };
            auto make_go = [&](int64_t pid, const char* name, bool active,
                               std::initializer_list<int64_t> comp_pids) {
                std::vector<uint8_t> p;
                pu32(p, static_cast<uint32_t>(comp_pids.size()));
                for (int64_t cp : comp_pids) ppptr(p, 0, cp);
                pu32(p, 5u); // UI layer
                pstr(p, name);
                pu16(p, 0u); // tag
                pu8(p, active ? 1u : 0u);
                objs.push_back({pid, 1, std::move(p)});
            };
            auto make_rt = [&](int64_t pid, int64_t go_pid, int64_t parent_pid,
                               std::initializer_list<int64_t> child_pids, float anch_y) {
                std::vector<uint8_t> p;
                ppptr(p, 0, go_pid);
                pf32(p, 0); pf32(p, 0); pf32(p, 0); pf32(p, 1); // rot
                pf32(p, 0); pf32(p, 0); pf32(p, 0);             // pos
                pf32(p, 1); pf32(p, 1); pf32(p, 1);             // scale
                pu32(p, static_cast<uint32_t>(child_pids.size()));
                for (int64_t ch : child_pids) ppptr(p, 0, ch);
                ppptr(p, 0, parent_pid);
                pf32(p, 0.5f); pf32(p, 0.5f); // anchorMin
                pf32(p, 0.5f); pf32(p, 0.5f); // anchorMax
                pf32(p, 0.0f); pf32(p, anch_y); // anchoredPosition
                pf32(p, 200.0f); pf32(p, 200.0f); // sizeDelta
                pf32(p, 0.5f); pf32(p, 0.5f); // pivot
                objs.push_back({pid, 224, std::move(p)});
            };
            auto make_dense_clip = [&](int64_t pid, const char* name, float stop_t,
                                       const std::vector<float>& f0_vals,
                                       const std::vector<float>& f1_vals,
                                       const std::vector<std::tuple<uint32_t, uint32_t, int32_t>>& bindings) {
                std::vector<uint8_t> p;
                pstr(p, name);
                pu8(p, 0); pu8(p, 0); pu8(p, 1); pu8(p, 0); // legacy, compressed, hq, pad
                for (int i = 0; i < 7; ++i) pu32(p, 0);     // 7 empty legacy curve vectors
                pf32(p, 60.0f); // sampleRate
                pi32(p, 0);     // wrapMode
                pzeros(p, 24u); // bounds
                pu32(p, 0u);    // m_MuscleClipSize
                pzeros(p, 40u + 12u + 16u); // RootX + LookAt
                pu32(p, 0u);    // goals
                for (int h = 0; h < 2; ++h) { pzeros(p, 40u); pu32(p, 0u); pzeros(p, 16u); }
                pu32(p, 0u); // dof
                pu32(p, 0u); // tdof
                pzeros(p, 4u * 40u + 12u);
                pu32(p, 0u); // streamed words = 0
                pu32(p, 0u); // streamed curve count = 0
                const uint32_t ncurves = static_cast<uint32_t>(f0_vals.size());
                pi32(p, 2);        // dense_frame_count = 2
                pu32(p, ncurves);  // dense_curve_count
                pf32(p, 1.0f / std::max(0.01f, stop_t)); // dense_sample_rate so frame 1 == stop_t
                pf32(p, 0.0f);     // dense_begin_time
                pu32(p, ncurves * 2u);
                for (float v : f0_vals) pf32(p, v);
                for (float v : f1_vals) pf32(p, v);
                pu32(p, 0u); // const_curves
                pf32(p, 0.0f); pf32(p, stop_t); // start_time, stop_time
                pzeros(p, 16u);
                pu32(p, 0u); pu32(p, 0u); pu32(p, 0u); // idx, vd, rp
                pzeros(p, 12u); // mirror, loopTime, flags, pad
                pu32(p, static_cast<uint32_t>(bindings.size()));
                for (const auto& [ph, ah, tid] : bindings) {
                    pu32(p, ph); pu32(p, ah);
                    ppptr(p, 0, 0);
                    pi32(p, tid);
                    pu8(p, 0); pu8(p, 0); pu8(p, 0); pu8(p, 0);
                }
                pu32(p, 0u); // m_Events
                objs.push_back({pid, 74, std::move(p)});
            };

            // MonoScripts
            make_ms(10, "Image", "UnityEngine.UI", "UnityEngine.UI");
            make_ms(11, "TimelineAsset", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(12, "GroupTrack", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(13, "AnimationTrack", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(14, "ActivationTrack", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(15, "AnimationPlayableAsset", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(16, "LocalizeImage", "WitchTrials.Views", "Assembly-CSharp");

            // Scene hierarchy: BannerRoot (Canvas, CanvasGroup, Animator, PlayableDirector)
            //   -> Letter01 (RectTransform, CanvasGroup, Image, LocalizeImage)
            //   -> PopupBadge (RectTransform, active=false; controlled by ActivationTrack)
            make_go(100, "BannerRoot", true, {101, 102, 103, 104, 105});
            make_rt(101, 100, 0, {201, 301}, 0.0f);
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 100); pu8(p, 1); pzeros(p, 3);
                pi32(p, 0); ppptr(p, 0, 0); pf32(p, 100.0f);
                objs.push_back({102, 223, std::move(p)}); // Canvas
            }
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 100); pu8(p, 1); pzeros(p, 3);
                pf32(p, 1.0f); pu8(p, 1); pu8(p, 1); pu8(p, 0); pu8(p, 0);
                objs.push_back({103, 225, std::move(p)}); // CanvasGroup (alpha=1, untouched)
            }
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 100); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 0); ppptr(p, 0, 0);
                objs.push_back({104, 95, std::move(p)}); // Animator
            }
            {
                // PlayableDirector: m_PlayableAsset=500, PlayOnAwake=1, WrapMode=None(2),
                // UpdateMode=GameTime(1), InitialTime=0.0, m_SceneBindings=[510->104, 512->100, 513->300]
                std::vector<uint8_t> p;
                ppptr(p, 0, 100); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 500);
                pi32(p, 1); pi32(p, 2); pi32(p, 1);
                pf64(p, 0.0);
                pu32(p, 3u);
                ppptr(p, 0, 510); ppptr(p, 0, 104); // AnimTrack1 -> Animator on BannerRoot
                ppptr(p, 0, 512); ppptr(p, 0, 100); // AnimTrack2 (infinite clip) -> BannerRoot
                ppptr(p, 0, 513); ppptr(p, 0, 300); // ActivationTrack -> PopupBadge GO
                pu32(p, 0u); // m_ExposedReferences
                objs.push_back({105, 320, std::move(p)});
            }

            make_go(200, "Letter01", true, {201, 202, 203, 204});
            make_rt(201, 200, 101, {}, 99.0f); // Default anch_y=99 (must be overridden on frame 0!)
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 200); pu8(p, 1); pzeros(p, 3);
                pf32(p, 0.9f); pu8(p, 1); pu8(p, 1); pu8(p, 0); pu8(p, 0);
                objs.push_back({202, 225, std::move(p)}); // CanvasGroup
            }
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 200); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 10); pstr(p, "");
                pf32(p, 1.0f); pf32(p, 0.5f); pf32(p, 0.25f); pf32(p, 0.8f); // m_Color
                objs.push_back({203, 114, std::move(p)}); // Image
            }
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 200); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 16); pstr(p, "");
                ppptr(p, 0, 203); // targetImage -> sibling Image
                objs.push_back({204, 114, std::move(p)}); // LocalizeImage
            }

            make_go(300, "PopupBadge", false, {301});
            make_rt(301, 300, 101, {}, 0.0f);

            // AnimationClip #400 ("Start_Present", 1.0s): animates Letter01 anchY, scale, CG alpha, Image color.a
            const uint32_t kPathLetter = crc32("Letter01");
            const uint32_t kPathRoot = crc32("");
            make_dense_clip(400, "Start_Present", 1.0f,
                            {-100.0f, 0.5f, 0.5f, 1.0f, 0.0f, 0.0f},
                            {0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f},
                            {
                                {kPathLetter, crc32("m_AnchoredPosition.y"), 224},
                                {kPathLetter, 3u, 4}, // Transform.localScale (3 curves)
                                {kPathLetter, crc32("m_Alpha"), 225},
                                {kPathLetter, crc32("m_Color.a"), 114},
                            });
            // AnimationClip #401 ("Recorded", 1.0s): infinite clip rotating BannerRoot Z 0 -> 90 deg
            make_dense_clip(401, "Recorded", 1.0f, {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 90.0f},
                            {{kPathRoot, 4u, 4}});

            // AnimationPlayableAsset #450 -> Clip #400
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 15); pstr(p, "Start_Present_APA");
                ppptr(p, 0, 400); pi32(p, 2); // loop=Off
                objs.push_back({450, 114, std::move(p)});
            }
            // AnimationTrack #510 -> m_Clips=[{start=0, clipIn=0, asset=450, dur=1.0, scale=1.0}]
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 13); pstr(p, "Animation Track");
                pu8(p, 0); pzeros(p, 3); // m_Muted=false
                pu32(p, 1u);             // m_Clips.count = 1
                pf64(p, 0.0); pf64(p, 0.0); ppptr(p, 0, 450); pf64(p, 1.0); pf64(p, 1.0);
                pi32(p, 0); pi32(p, 0);
                ppptr(p, 0, 0); // m_InfiniteClip = null
                objs.push_back({510, 114, std::move(p)});
            }
            // AnimationTrack #512 -> m_InfiniteClip = #401
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 13); pstr(p, "Infinite Track");
                pu8(p, 0); pzeros(p, 3);
                pu32(p, 0u); // m_Clips empty
                ppptr(p, 0, 401);
                objs.push_back({512, 114, std::move(p)});
            }
            // ActivationTrack #513 -> active in [0.25, 0.75), m_PostPlaybackState = 2 (Revert)
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 14); pstr(p, "Activation Track");
                pu8(p, 0); pzeros(p, 3);
                pu32(p, 1u);
                pf64(p, 0.25); pf64(p, 0.0); ppptr(p, 0, 0); pf64(p, 0.5); pf64(p, 1.0);
                pi32(p, 0); pi32(p, 0);
                pi32(p, 2); // Revert
                objs.push_back({513, 114, std::move(p)});
            }
            // GroupTrack #511 -> m_Children = [512, 513]
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 12); pstr(p, "Group");
                pu8(p, 0); pzeros(p, 3);
                pu32(p, 2u);
                ppptr(p, 0, 512); ppptr(p, 0, 513);
                objs.push_back({511, 114, std::move(p)});
            }
            // TimelineAsset #500 -> m_Tracks = [510, 511]
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 11); pstr(p, "StartTimeline");
                pu32(p, 2u);
                ppptr(p, 0, 510); ppptr(p, 0, 511);
                pf64(p, 0.0); // m_FixedDuration
                pi32(p, 0);   // m_DurationMode = BasedOnClips
                objs.push_back({500, 114, std::move(p)});
            }

            // Assemble SerializedFile v22 into temp directory
            std::vector<int32_t> type_cids;
            std::unordered_map<int32_t, int32_t> cid_to_tidx;
            for (const auto& o : objs) {
                if (!cid_to_tidx.count(o.cid)) {
                    cid_to_tidx[o.cid] = static_cast<int32_t>(type_cids.size());
                    type_cids.push_back(o.cid);
                }
            }
            std::vector<uint8_t> data_blob;
            std::vector<uint64_t> offsets;
            for (const auto& o : objs) {
                while ((data_blob.size() % 8u) != 0u) data_blob.push_back(0u);
                offsets.push_back(data_blob.size());
                data_blob.insert(data_blob.end(), o.payload.begin(), o.payload.end());
            }
            std::vector<uint8_t> meta;
            pcstr(meta, "6000.0.48f1");
            pi32(meta, 19);
            pu8(meta, 0);
            pu32(meta, static_cast<uint32_t>(type_cids.size()));
            for (int32_t cid : type_cids) {
                pi32(meta, cid);
                pu8(meta, 0);
                pu16(meta, 0xFFFFu);
                if (cid == 114) pzeros(meta, 16u);
                pzeros(meta, 16u);
            }
            pu32(meta, static_cast<uint32_t>(objs.size()));
            while ((meta.size() % 4u) != 0u) pu8(meta, 0);
            for (size_t i = 0; i < objs.size(); ++i) {
                pi64(meta, objs[i].pid);
                pu64(meta, offsets[i]);
                pu32(meta, static_cast<uint32_t>(objs[i].payload.size()));
                pi32(meta, cid_to_tidx[objs[i].cid]);
            }
            pu32(meta, 0u); // script types
            pu32(meta, 0u); // externals
            const uint64_t data_off = 48u + meta.size();
            const uint64_t total_sz = data_off + data_blob.size();
            std::vector<uint8_t> sf_bytes;
            pbe32(sf_bytes, 0u); pbe32(sf_bytes, 0u); pbe32(sf_bytes, 22u); pbe32(sf_bytes, 0u);
            pu8(sf_bytes, 0u); pzeros(sf_bytes, 3u);
            pbe32(sf_bytes, static_cast<uint32_t>(meta.size()));
            pbe64(sf_bytes, total_sz);
            pbe64(sf_bytes, data_off);
            pbe64(sf_bytes, 0u);
            sf_bytes.insert(sf_bytes.end(), meta.begin(), meta.end());
            sf_bytes.insert(sf_bytes.end(), data_blob.begin(), data_blob.end());

            const auto tmp_dir =
                std::filesystem::temp_directory_path() / "proscenia_test_timeline_pd";
            std::error_code ec;
            std::filesystem::remove_all(tmp_dir, ec);
            std::filesystem::create_directories(tmp_dir, ec);
            {
                std::ofstream ofs(tmp_dir / "level0", std::ios::binary);
                ofs.write(reinterpret_cast<const char*>(sf_bytes.data()),
                          static_cast<std::streamsize>(sf_bytes.size()));
            }

            proscenia::AssetDatabase assets(tmp_dir.string());
            proscenia::UnityObjectBridge bridge;
            PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
            PROSCENIA_EXPECT(bridge.materialize_scene(host, "level0") >= 1u);

            const auto* root_go = bridge.find_go_by_name("BannerRoot");
            const auto* letter_go = bridge.find_go_by_name("Letter01");
            const auto* badge_go = bridge.find_go_by_name("PopupBadge");
            PROSCENIA_EXPECT(root_go && letter_go && badge_go && letter_go->transform);

            const proscenia::NativeAssetObject* pd_nat = nullptr;
            const proscenia::NativeAssetObject* root_cg = nullptr;
            const proscenia::NativeAssetObject* letter_cg = nullptr;
            const proscenia::NativeAssetObject* letter_img = nullptr;
            for (const auto* c : root_go->components) {
                if (c && c->class_id == 320) pd_nat = c;
                if (c && c->class_id == 225) root_cg = c;
            }
            for (const auto* c : letter_go->components) {
                if (c && c->class_id == 225) letter_cg = c;
                if (c && c->class_id == 114 && c->ui_has_graphic) letter_img = c;
            }
            PROSCENIA_EXPECT(pd_nat && root_cg && letter_cg && letter_img);

            // Verify PlayableDirector duration resolves directly from TimelineAsset (1.0s, not 0.25s)
            // and m_SceneBindings are queryable via HasGenericBinding.
            proscenia_value_t dur_arg{};
            dur_arg.kind = PROSCENIA_VAL_PTR;
            dur_arg.as.ptr = const_cast<proscenia::NativeAssetObject*>(pd_nat);
            proscenia_value_t res{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Playables.PlayableDirector::get_duration_Injected",
                                 1, &dur_arg, &res, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT_NEAR(static_cast<float>(res.as.f64), 1.0f, 1e-4f);

            // Awaken: PlayOnAwake starts PlayableDirector and immediately evaluates frame 0 (t=0.0).
            bridge.awaken_instantiated_behaviours(host);
            PROSCENIA_EXPECT(pd_nat->pd_state == 1);
            PROSCENIA_EXPECT(root_cg->canvas_alpha_touched); // Auto-touched for PlayableDirector Canvas
            PROSCENIA_EXPECT_NEAR(letter_go->transform->anchored_position.y, -100.0f, 1e-3f);
            PROSCENIA_EXPECT_NEAR(letter_go->transform->local_scale.x, 0.5f, 1e-3f);
            PROSCENIA_EXPECT_NEAR(letter_cg->canvas_alpha, 0.0f, 1e-3f);
            PROSCENIA_EXPECT_NEAR(letter_img->ui_color.a, 0.0f, 1e-3f);
            PROSCENIA_EXPECT(!badge_go->active_self); // Outside ActivationTrack [0.25, 0.75)

            // Scrub/advance to t = 0.5s (30 ticks at 1/60s): halfway interpolated + badge active + 45 deg Z rot.
            for (int f = 0; f < 30; ++f) {
                bridge.tick_behaviour_update(host);
            }
            PROSCENIA_EXPECT_NEAR(letter_go->transform->anchored_position.y, -50.0f, 2.0f);
            PROSCENIA_EXPECT_NEAR(letter_go->transform->local_scale.x, 0.75f, 0.02f);
            PROSCENIA_EXPECT_NEAR(letter_cg->canvas_alpha, 0.5f, 0.02f);
            PROSCENIA_EXPECT_NEAR(letter_img->ui_color.a, 0.5f, 0.02f);
            PROSCENIA_EXPECT_NEAR(letter_img->ui_color.g, 0.5f, 1e-3f); // Untouched RGB preserved!
            PROSCENIA_EXPECT(badge_go->active_self);                    // Active inside [0.25, 0.75)
            // 45 deg Z rotation => q.z = sin(22.5 deg) ~= 0.3827
            PROSCENIA_EXPECT_NEAR(root_go->transform->local_rotation.z, 0.3827f, 0.02f);

            // Advance past end (t >= 1.0s): director stops, final pose evaluated, badge reverts to inactive.
            for (int f = 0; f < 35; ++f) {
                bridge.tick_behaviour_update(host);
            }
            PROSCENIA_EXPECT(pd_nat->pd_state == 0 && pd_nat->pd_done);
            PROSCENIA_EXPECT_NEAR(letter_go->transform->anchored_position.y, 0.0f, 1e-3f);
            PROSCENIA_EXPECT_NEAR(letter_go->transform->local_scale.x, 1.0f, 1e-3f);
            PROSCENIA_EXPECT_NEAR(letter_cg->canvas_alpha, 1.0f, 1e-3f);
            PROSCENIA_EXPECT_NEAR(letter_img->ui_color.a, 1.0f, 1e-3f);
            PROSCENIA_EXPECT(!badge_go->active_self); // Reverted on stop (m_PostPlaybackState == 2)

            // Regression check: Object.Destroy runs OnDisable on LocalizeImage BEFORE sibling Image
            // loses m_CachedPtr.
            proscenia_vm_object_t root_vm = PROSCENIA_VM_HANDLE_NULL;
            PROSCENIA_EXPECT(host->vtable->resolve_handle(host, root_go->gc_handle, &root_vm) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia_value_t destroy_args[2]{};
            destroy_args[0].kind = PROSCENIA_VAL_OBJECT;
            destroy_args[0].as.obj = root_vm;
            destroy_args[1].kind = PROSCENIA_VAL_F32;
            destroy_args[1].as.f32 = 0.0f;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Object::Destroy", 2, destroy_args, nullptr,
                                 nullptr) == PROSCENIA_SCRIPT_OK);
            bridge.tick_coroutines(host, 1.0f / 60.0f);
            PROSCENIA_EXPECT(loc_chk.on_disable_called);
            PROSCENIA_EXPECT(loc_chk.sibling_img_alive_during_on_disable);
            PROSCENIA_EXPECT(letter_img->destroyed);
            s_cached_ptrs = nullptr;
            s_asm_map = nullptr;

            bridge.release_all(host);
            runtime.shutdown();
            host->vtable = orig_vt;
            host->vtable->destroy(host);
            std::filesystem::remove_all(tmp_dir, ec);
        });

    proscenia::test::register_test(
        "script_abi.playable_director_control_track_exposed_refs_and_offsets", [] {
            proscenia_script_host_t* host = nullptr;
            PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia::Runtime runtime(host);
            PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

            proscenia_vm_assembly_t asm_core = 0, asm_tl = 0;
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule",
                                                               nullptr, 0, &asm_core, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "Unity.Timeline", nullptr, 0,
                                                               &asm_tl, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            runtime.register_loaded_assembly("UnityEngine.CoreModule", asm_core);
            runtime.register_loaded_assembly("Unity.Timeline", asm_tl);

            auto reg_cls = [&](proscenia_vm_assembly_t a, const char* ns, const char* name) {
                proscenia_vm_class_t c = 0;
                PROSCENIA_EXPECT(proscenia_mock_register_class(host, a, ns, name, &c) ==
                                 PROSCENIA_SCRIPT_OK);
                return c;
            };
            (void)reg_cls(asm_core, "UnityEngine", "GameObject");
            (void)reg_cls(asm_core, "UnityEngine", "Transform");
            (void)reg_cls(asm_core, "UnityEngine", "Component");
            (void)reg_cls(asm_core, "UnityEngine", "Animator");
            (void)reg_cls(asm_core, "UnityEngine", "AnimationClip");
            (void)reg_cls(asm_core, "UnityEngine", "SpriteRenderer");
            (void)reg_cls(asm_core, "UnityEngine", "Material");
            (void)reg_cls(asm_core, "UnityEngine", "AudioSource");
            (void)reg_cls(asm_core, "UnityEngine", "AudioClip");
            (void)reg_cls(asm_core, "UnityEngine.Playables", "PlayableDirector");

            const auto cls_vec3 = reg_cls(asm_core, "UnityEngine", "Vector3");
            const auto cls_prop_name = reg_cls(asm_core, "UnityEngine", "PropertyName");
            const auto cls_exp_ref = reg_cls(asm_core, "UnityEngine", "ExposedReference`1");
            const auto cls_tl_asset = reg_cls(asm_tl, "UnityEngine.Timeline", "TimelineAsset");
            const auto cls_anim_tr = reg_cls(asm_tl, "UnityEngine.Timeline", "AnimationTrack");
            const auto cls_ctrl_tr = reg_cls(asm_tl, "UnityEngine.Timeline", "ControlTrack");
            const auto cls_aud_tr = reg_cls(asm_tl, "UnityEngine.Timeline", "AudioTrack");
            const auto cls_tl_clip = reg_cls(asm_tl, "UnityEngine.Timeline", "TimelineClip");
            const auto cls_cpa = reg_cls(asm_tl, "UnityEngine.Timeline", "ControlPlayableAsset");
            const auto cls_aud_pa = reg_cls(asm_tl, "UnityEngine.Timeline", "AudioPlayableAsset");

            auto reg_fld = [&](proscenia_vm_class_t c, const char* nm, proscenia_field_kind_t k,
                               proscenia_field_kind_t ek = PROSCENIA_FIELD_UNSUPPORTED,
                               uint32_t sz = 4) {
                uint32_t fid = 0;
                PROSCENIA_EXPECT(proscenia_mock_register_field(host, c, nm, k, ek, sz, &fid) ==
                                 PROSCENIA_SCRIPT_OK);
                return fid;
            };
            reg_fld(cls_vec3, "x", PROSCENIA_FIELD_F32);
            reg_fld(cls_vec3, "y", PROSCENIA_FIELD_F32);
            reg_fld(cls_vec3, "z", PROSCENIA_FIELD_F32);

            // UnityEngine.PropertyName has 0 [SerializeField] fields in real Unity (internal int id).
            // ExposedReference<T> has exposedName (PropertyName) + defaultValue (UnityEngine.Object).
            reg_fld(cls_exp_ref, "exposedName", PROSCENIA_FIELD_SERIALIZABLE_VALUE,
                    PROSCENIA_FIELD_UNSUPPORTED, 4);
            reg_fld(cls_exp_ref, "defaultValue", PROSCENIA_FIELD_UNITY_OBJECT);

            reg_fld(cls_tl_asset, "m_Tracks", PROSCENIA_FIELD_LIST, PROSCENIA_FIELD_UNITY_OBJECT);
            reg_fld(cls_tl_asset, "m_FixedDuration", PROSCENIA_FIELD_F64,
                    PROSCENIA_FIELD_UNSUPPORTED, 8);
            reg_fld(cls_tl_asset, "m_DurationMode", PROSCENIA_FIELD_I32);

            reg_fld(cls_anim_tr, "m_Muted", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_anim_tr, "m_Clips", PROSCENIA_FIELD_LIST,
                    PROSCENIA_FIELD_SERIALIZABLE_CLASS);
            reg_fld(cls_anim_tr, "m_InfiniteClipOffsetPosition", PROSCENIA_FIELD_SERIALIZABLE_VALUE,
                    PROSCENIA_FIELD_UNSUPPORTED, 12);
            reg_fld(cls_anim_tr, "m_InfiniteClipOffsetEulerAngles",
                    PROSCENIA_FIELD_SERIALIZABLE_VALUE, PROSCENIA_FIELD_UNSUPPORTED, 12);
            reg_fld(cls_anim_tr, "m_InfiniteClip", PROSCENIA_FIELD_UNITY_OBJECT);

            reg_fld(cls_ctrl_tr, "m_Muted", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_ctrl_tr, "m_Clips", PROSCENIA_FIELD_LIST,
                    PROSCENIA_FIELD_SERIALIZABLE_CLASS);

            reg_fld(cls_aud_tr, "m_Muted", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_aud_tr, "m_Clips", PROSCENIA_FIELD_LIST,
                    PROSCENIA_FIELD_SERIALIZABLE_CLASS);

            reg_fld(cls_tl_clip, "m_Start", PROSCENIA_FIELD_F64, PROSCENIA_FIELD_UNSUPPORTED, 8);
            reg_fld(cls_tl_clip, "m_ClipIn", PROSCENIA_FIELD_F64, PROSCENIA_FIELD_UNSUPPORTED, 8);
            reg_fld(cls_tl_clip, "m_Asset", PROSCENIA_FIELD_UNITY_OBJECT);
            reg_fld(cls_tl_clip, "m_Duration", PROSCENIA_FIELD_F64, PROSCENIA_FIELD_UNSUPPORTED, 8);
            reg_fld(cls_tl_clip, "m_TimeScale", PROSCENIA_FIELD_F64, PROSCENIA_FIELD_UNSUPPORTED,
                    8);

            reg_fld(cls_cpa, "sourceGameObject", PROSCENIA_FIELD_SERIALIZABLE_VALUE,
                    PROSCENIA_FIELD_UNSUPPORTED, 16);
            reg_fld(cls_cpa, "prefabGameObject", PROSCENIA_FIELD_UNITY_OBJECT);
            reg_fld(cls_cpa, "updateParticle", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_cpa, "particleRandomSeed", PROSCENIA_FIELD_U32);
            reg_fld(cls_cpa, "updateDirector", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_cpa, "updateITimeControl", PROSCENIA_FIELD_BOOL,
                    PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_cpa, "searchHierarchy", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED,
                    1);
            reg_fld(cls_cpa, "active", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);
            reg_fld(cls_cpa, "postPlayback", PROSCENIA_FIELD_I32);
            reg_fld(cls_cpa, "directorOnClipEnd", PROSCENIA_FIELD_I32);

            reg_fld(cls_aud_pa, "m_Clip", PROSCENIA_FIELD_UNITY_OBJECT);
            reg_fld(cls_aud_pa, "m_Loop", PROSCENIA_FIELD_BOOL, PROSCENIA_FIELD_UNSUPPORTED, 1);

            const auto* orig_vt = host->vtable;
            static const proscenia_script_host_vtable_t* s_orig_vt2 = nullptr;
            static proscenia_vm_class_t s_cls_vec3 = 0;
            static proscenia_vm_class_t s_cls_pn = 0;
            static proscenia_vm_class_t s_cls_exp = 0;
            static proscenia_vm_class_t s_cls_clip2 = 0;
            static std::unordered_map<std::string, proscenia_vm_assembly_t>* s_asm_map2 = nullptr;
            static std::unordered_map<proscenia_vm_object_t, void*>* s_cached_ptrs2 = nullptr;
            std::unordered_map<std::string, proscenia_vm_assembly_t> asm_map{
                {"UnityEngine.CoreModule", asm_core},
                {"UnityEngine.AnimationModule", asm_core},
                {"UnityEngine.AudioModule", asm_core},
                {"UnityEngine.DirectorModule", asm_core},
                {"Unity.Timeline", asm_tl},
            };
            std::unordered_map<proscenia_vm_object_t, void*> cached_ptrs;
            s_orig_vt2 = orig_vt;
            s_cls_vec3 = cls_vec3;
            s_cls_pn = cls_prop_name;
            s_cls_exp = cls_exp_ref;
            s_cls_clip2 = cls_tl_clip;
            s_asm_map2 = &asm_map;
            s_cached_ptrs2 = &cached_ptrs;
            proscenia_script_host_vtable_t wrapped_vt = *orig_vt;
            wrapped_vt.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                          const char* field_name,
                                          void* ptr_val) -> proscenia_script_status_t {
                if (s_cached_ptrs2 && field_name && std::strcmp(field_name, "m_CachedPtr") == 0) {
                    (*s_cached_ptrs2)[obj] = ptr_val;
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            wrapped_vt.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                          const char* field_name,
                                          void** out_ptr) -> proscenia_script_status_t {
                if (s_cached_ptrs2 && field_name && std::strcmp(field_name, "m_CachedPtr") == 0 &&
                    out_ptr) {
                    auto it = s_cached_ptrs2->find(obj);
                    *out_ptr = (it != s_cached_ptrs2->end()) ? it->second : nullptr;
                    return PROSCENIA_SCRIPT_OK;
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            wrapped_vt.load_assembly_bytes = [](proscenia_script_host_t*, const char* name,
                                                const uint8_t*, size_t,
                                                proscenia_vm_assembly_t* out_asm,
                                                proscenia_error_buf_t*) -> proscenia_script_status_t {
                if (s_asm_map2 && name && out_asm) {
                    if (auto it = s_asm_map2->find(name); it != s_asm_map2->end()) {
                        *out_asm = it->second;
                        return PROSCENIA_SCRIPT_OK;
                    }
                }
                return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
            };
            wrapped_vt.get_serializable_fields =
                [](proscenia_script_host_t* h, proscenia_vm_class_t c, proscenia_field_desc_t* out,
                   size_t cap, size_t* out_cnt) -> proscenia_script_status_t {
                const auto st = s_orig_vt2->get_serializable_fields(h, c, out, cap, out_cnt);
                if (st == PROSCENIA_SCRIPT_OK && out && out_cnt) {
                    const size_t n = std::min(cap, *out_cnt);
                    for (size_t i = 0; i < n; ++i) {
                        if (!out[i].name) continue;
                        if (std::strcmp(out[i].name, "m_InfiniteClipOffsetPosition") == 0 ||
                            std::strcmp(out[i].name, "m_InfiniteClipOffsetEulerAngles") == 0) {
                            out[i].value_class = s_cls_vec3;
                        } else if (std::strcmp(out[i].name, "exposedName") == 0) {
                            out[i].value_class = s_cls_pn;
                        } else if (std::strcmp(out[i].name, "sourceGameObject") == 0) {
                            out[i].value_class = s_cls_exp;
                        } else if (std::strcmp(out[i].name, "m_Clips") == 0) {
                            out[i].value_class = s_cls_clip2;
                        }
                    }
                }
                return st;
            };
            wrapped_vt.set_field_list_or_array = [](proscenia_script_host_t*, proscenia_vm_object_t,
                                                    uint32_t, proscenia_field_kind_t,
                                                    proscenia_vm_class_t, proscenia_field_kind_t,
                                                    const proscenia_value_t*,
                                                    size_t) -> proscenia_script_status_t {
                return PROSCENIA_SCRIPT_OK;
            };
            host->vtable = &wrapped_vt;

            auto pu8 = [](std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); };
            auto pu16 = [](std::vector<uint8_t>& b, uint16_t v) {
                b.push_back(static_cast<uint8_t>(v & 0xFFu));
                b.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
            };
            auto pu32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto pi32 = [&](std::vector<uint8_t>& b, int32_t v) {
                pu32(b, static_cast<uint32_t>(v));
            };
            auto pu64 = [](std::vector<uint8_t>& b, uint64_t v) {
                for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto pi64 = [&](std::vector<uint8_t>& b, int64_t v) {
                pu64(b, static_cast<uint64_t>(v));
            };
            auto pf32 = [&](std::vector<uint8_t>& b, float v) {
                uint32_t u = 0;
                std::memcpy(&u, &v, 4);
                pu32(b, u);
            };
            auto pf64 = [&](std::vector<uint8_t>& b, double v) {
                uint64_t u = 0;
                std::memcpy(&u, &v, 8);
                pu64(b, u);
            };
            auto pbe32 = [](std::vector<uint8_t>& b, uint32_t v) {
                for (int i = 3; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto pbe64 = [](std::vector<uint8_t>& b, uint64_t v) {
                for (int i = 7; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
            };
            auto pstr = [&](std::vector<uint8_t>& b, std::string_view s) {
                pu32(b, static_cast<uint32_t>(s.size()));
                for (char c : s) b.push_back(static_cast<uint8_t>(c));
                while ((b.size() % 4u) != 0u) b.push_back(0u);
            };
            auto pcstr = [](std::vector<uint8_t>& b, std::string_view s) {
                for (char c : s) b.push_back(static_cast<uint8_t>(c));
                b.push_back(0u);
            };
            auto pzeros = [](std::vector<uint8_t>& b, size_t n) { b.insert(b.end(), n, 0u); };
            auto ppptr = [&](std::vector<uint8_t>& b, int32_t fid, int64_t pid) {
                pi32(b, fid);
                pi64(b, pid);
            };
            auto crc32 = [](std::string_view s) -> uint32_t {
                uint32_t crc = 0xFFFFFFFFu;
                for (char ch : s) {
                    crc ^= static_cast<unsigned char>(ch);
                    for (int bi = 0; bi < 8; ++bi) {
                        crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
                    }
                }
                return ~crc;
            };

            struct RawObj {
                int64_t pid;
                int32_t cid;
                std::vector<uint8_t> payload;
            };
            std::vector<RawObj> objs;
            auto make_ms = [&](int64_t pid, const char* cls_nm, const char* ns_nm,
                               const char* asm_nm) {
                std::vector<uint8_t> p;
                pstr(p, cls_nm); pi32(p, 0); pzeros(p, 16u);
                pstr(p, cls_nm); pstr(p, ns_nm); pstr(p, asm_nm);
                objs.push_back({pid, 115, std::move(p)});
            };
            auto make_go = [&](int64_t pid, const char* nm, bool act,
                               std::initializer_list<int64_t> comps) {
                std::vector<uint8_t> p;
                pu32(p, static_cast<uint32_t>(comps.size()));
                for (int64_t c : comps) ppptr(p, 0, c);
                pu32(p, 0u); pstr(p, nm); pu16(p, 0u); pu8(p, act ? 1u : 0u);
                objs.push_back({pid, 1, std::move(p)});
            };
            auto make_tr = [&](int64_t pid, int64_t go_pid, int64_t parent_pid,
                               std::initializer_list<int64_t> chs, float px, float py) {
                std::vector<uint8_t> p;
                ppptr(p, 0, go_pid);
                pf32(p, 0.f); pf32(p, 0.f); pf32(p, 0.f); pf32(p, 1.f);
                pf32(p, px); pf32(p, py); pf32(p, 0.f);
                pf32(p, 1.f); pf32(p, 1.f); pf32(p, 1.f);
                pu32(p, static_cast<uint32_t>(chs.size()));
                for (int64_t c : chs) ppptr(p, 0, c);
                ppptr(p, 0, parent_pid);
                objs.push_back({pid, 4, std::move(p)});
            };
            struct BindSpec {
                uint32_t path_h, attr_h;
                int32_t tid;
                uint8_t custom_type;
            };
            auto make_dense_clip = [&](int64_t pid, const char* nm, float dur,
                                       const std::vector<float>& f0, const std::vector<float>& f1,
                                       const std::vector<BindSpec>& binds) {
                std::vector<uint8_t> p;
                pstr(p, nm); pu8(p, 0); pu8(p, 0); pu8(p, 1); pu8(p, 0);
                for (int i = 0; i < 7; ++i) pu32(p, 0u);
                pf32(p, 60.0f); pi32(p, 0); pzeros(p, 24u);
                pu32(p, 1u); pzeros(p, 40u + 12u + 16u);
                pu32(p, 0u);
                for (int hi = 0; hi < 2; ++hi) { pzeros(p, 40u); pu32(p, 0u); pzeros(p, 16u); }
                pu32(p, 0u); pu32(p, 0u); pzeros(p, 4u * 40u + 12u);
                pu32(p, 0u); pu32(p, 0u);
                pi32(p, 2); pu32(p, static_cast<uint32_t>(f0.size()));
                pf32(p, 1.0f / std::max(dur, 1e-4f)); pf32(p, 0.0f);
                pu32(p, static_cast<uint32_t>(f0.size() + f1.size()));
                for (float v : f0) pf32(p, v);
                for (float v : f1) pf32(p, v);
                pu32(p, 0u);
                pf32(p, 0.0f); pf32(p, dur);
                pzeros(p, 16u); pu32(p, 0u); pu32(p, 0u); pu32(p, 0u);
                pzeros(p, 12u);
                pu32(p, static_cast<uint32_t>(binds.size()));
                for (const auto& b : binds) {
                    pu32(p, b.path_h); pu32(p, b.attr_h); ppptr(p, 0, 0); pi32(p, b.tid);
                    pu8(p, b.custom_type); pu8(p, 0); pu8(p, 0); pu8(p, 0);
                }
                pu32(p, 0u);
                objs.push_back({pid, 74, std::move(p)});
            };

            make_ms(11, "TimelineAsset", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(12, "AnimationTrack", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(13, "ControlTrack", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(14, "ControlPlayableAsset", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(15, "AudioTrack", "UnityEngine.Timeline", "Unity.Timeline");
            make_ms(16, "AudioPlayableAsset", "UnityEngine.Timeline", "Unity.Timeline");

            // CutInRoot (PlayableDirector, AudioSource)
            //   -> Banner (Animator, SpriteRenderer + Material with _Tick float property)
            //   -> GlassVfx (active=false; controlled by ControlTrack exposed ref "1122628161")
            //        -> SubDirector (nested PlayableDirector animating SubProp)
            make_go(100, "CutInRoot", true, {101, 102, 103});
            make_tr(101, 100, 0, {201, 301}, 0.0f, 0.0f);
            {
                // PlayableDirector: PlayOnAwake=0 (manual Play via PlayableGraph), WrapMode=None(2),
                // m_SceneBindings=[510->202, 512->103], m_ExposedReferences=["1122628161" -> 300]
                std::vector<uint8_t> p;
                ppptr(p, 0, 100); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 500);
                pi32(p, 0); pi32(p, 2); pi32(p, 2); // PlayOnAwake=false, Wrap=None, Unscaled
                pf64(p, 0.0);
                pu32(p, 2u);
                ppptr(p, 0, 510); ppptr(p, 0, 202); // AnimTrack -> Banner Animator
                ppptr(p, 0, 512); ppptr(p, 0, 103); // AudioTrack -> CutInRoot AudioSource
                pu32(p, 1u);
                pstr(p, "1122628161"); ppptr(p, 0, 300); // ExposedRef -> GlassVfx GO
                objs.push_back({102, 320, std::move(p)});
            }
            {
                // AudioSource (class_id 82)
                std::vector<uint8_t> p;
                ppptr(p, 0, 100); pu8(p, 1); pzeros(p, 3);
                objs.push_back({103, 82, std::move(p)});
            }

            // Material #205 ("Glasses_Fix_Ema") with float property "_Tick" = 0.0
            {
                std::vector<uint8_t> p;
                pstr(p, "Glasses_Fix_Ema");
                ppptr(p, 0, 0); // m_Shader
                pu32(p, 0u); // m_ValidKeywords
                pu32(p, 0u); // m_InvalidKeywords
                pu32(p, 0u); // m_LightmapFlags
                pu8(p, 0); pu8(p, 0); pu8(p, 0); pu8(p, 0); // instancing + doubleSidedGI + align
                pi32(p, -1); // m_CustomRenderQueue
                pu32(p, 0u); // stringTagMap
                pu32(p, 0u); // disabledShaderPasses
                // UnityPropertySheet: m_TexEnvs(0), m_Ints(0), m_Floats(1: _Tick=0), m_Colors(0)
                pu32(p, 0u);
                pu32(p, 0u);
                pu32(p, 1u); pstr(p, "_Tick"); pf32(p, 0.0f);
                pu32(p, 0u);
                objs.push_back({205, 21, std::move(p)});
            }
            // Banner GO #200 (Transform, Animator, SpriteRenderer referencing Material #205)
            make_go(200, "Banner", true, {201, 202, 203});
            make_tr(201, 200, 101, {}, 0.0f, 0.0f);
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 200); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 0); ppptr(p, 0, 0);
                objs.push_back({202, 95, std::move(p)});
            }
            {
                // SpriteRenderer (class_id 212) in Unity 6000.x layout
                std::vector<uint8_t> p;
                ppptr(p, 0, 200);
                pu8(p, 1); // m_Enabled
                pzeros(p, 12); // 12 Renderer u8 flags (Unity 6000.x)
                pzeros(p, 3);  // align4
                pu32(p, 1u);   // m_RenderingLayerMask
                pi32(p, 0);    // m_RendererPriority
                pu32(p, 0u);   // m_LightmapIndex(u16) + m_LightmapIndexDynamic(u16)
                pf32(p, 1.f); pf32(p, 1.f); pf32(p, 0.f); pf32(p, 0.f); // m_LightmapTilingOffset
                pf32(p, 1.f); pf32(p, 1.f); pf32(p, 0.f); pf32(p, 0.f); // m_LightmapTilingOffsetDynamic
                pu32(p, 1u); ppptr(p, 0, 205); // m_Materials = [Material #205]
                pu32(p, 0u); // m_StaticBatchInfo(4)
                ppptr(p, 0, 0); ppptr(p, 0, 0); ppptr(p, 0, 0); // staticBatchRoot, probeAnchor, lightProbeVol
                pi32(p, 0); pi32(p, 0); // sortingLayerID, sortingLayer(i16)+sortingOrder(i16)
                ppptr(p, 0, 0); // m_Sprite
                pf32(p, 1.f); pf32(p, 1.f); pf32(p, 1.f); pf32(p, 1.f); // m_Color
                pu8(p, 0); pu8(p, 0); pu16(p, 0); // flipX, flipY + pad
                pi32(p, 0); pf32(p, 1.f); pf32(p, 1.f); // drawMode, size
                objs.push_back({203, 212, std::move(p)});
            }

            // GlassVfx GO #300 (initially inactive; activated by ControlTrack [0.5, 1.5))
            make_go(300, "GlassVfx", false, {301});
            make_tr(301, 300, 101, {311}, 0.0f, 0.0f);
            // Nested SubTarget GO #310 with PlayableDirector #312 (controlled via searchHierarchy=1)
            make_go(310, "SubTarget", true, {311, 312, 313});
            make_tr(311, 310, 301, {}, 0.0f, 0.0f);
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 310); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 600);
                pi32(p, 0); pi32(p, 2); pi32(p, 1);
                pf64(p, 0.0);
                pu32(p, 1u);
                ppptr(p, 0, 610); ppptr(p, 0, 313);
                pu32(p, 0u);
                objs.push_back({312, 320, std::move(p)});
            }
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 310); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 0); ppptr(p, 0, 0);
                objs.push_back({313, 95, std::move(p)});
            }
            // AudioClip #350 ("Crack_01")
            {
                std::vector<uint8_t> p;
                pstr(p, "Crack_01");
                pi32(p, 0); pi32(p, 2); pi32(p, 48000); pi32(p, 16); pf32(p, 0.5f);
                pu8(p, 0); pzeros(p, 3); pi32(p, 0); pu8(p, 1); pu8(p, 0); pu8(p, 0); pu8(p, 0);
                pstr(p, ""); pu64(p, 0); pu64(p, 0); pi32(p, 0);
                objs.push_back({350, 83, std::move(p)});
            }

            // AnimationClip #400 ("Recorded_1", 1.0s): root Transform.Position (4,0,0)->(0,0,0)
            // + MaterialProperty _Tick (customType=22, attr=(8<<28)|(crc32("_Tick")&0x0FFFFFFF)) 0->1.
            const uint32_t kTickAttr = (8u << 28u) | (crc32("_Tick") & 0x0FFFFFFFu);
            make_dense_clip(400, "Recorded_1", 1.0f, {4.0f, 0.0f, 0.0f, 0.0f},
                            {0.0f, 0.0f, 0.0f, 1.0f},
                            {{0u, 1u, 4, 0u}, {0u, kTickAttr, 212, 22u}});
            // Sub-timeline AnimationClip #620: scales SubTarget 1->3 over 1.0s
            make_dense_clip(620, "SubClip", 1.0f, {1.0f, 1.0f, 1.0f}, {3.0f, 3.0f, 3.0f},
                            {{0u, 3u, 4, 0u}});
            // Sub-timeline AnimationTrack #610 -> m_InfiniteClip=#620
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 12); pstr(p, "SubAnimTrack");
                pu8(p, 0); pzeros(p, 3);
                pu32(p, 0u);
                pf32(p, 0.f); pf32(p, 0.f); pf32(p, 0.f);
                pf32(p, 0.f); pf32(p, 0.f); pf32(p, 0.f);
                ppptr(p, 0, 620);
                objs.push_back({610, 114, std::move(p)});
            }
            // Sub-timeline TimelineAsset #600
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 11); pstr(p, "SubTimeline");
                pu32(p, 1u); ppptr(p, 0, 610);
                pf64(p, 0.0); pi32(p, 0);
                objs.push_back({600, 114, std::move(p)});
            }

            // Main AnimationTrack #510 with m_InfiniteClipOffsetPosition = (-48.0, -14.5, 0.0)
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 12); pstr(p, "CutInAnimTrack");
                pu8(p, 0); pzeros(p, 3);
                pu32(p, 0u); // m_Clips empty
                pf32(p, -48.0f); pf32(p, -14.5f); pf32(p, 0.0f); // m_InfiniteClipOffsetPosition
                pf32(p, 0.0f); pf32(p, 0.0f); pf32(p, 0.0f);     // m_InfiniteClipOffsetEulerAngles
                ppptr(p, 0, 400);                                // m_InfiniteClip
                objs.push_back({510, 114, std::move(p)});
            }
            // ControlPlayableAsset #520 (exact 72-byte Unity layout with PropertyName string!)
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 14); pstr(p, "ControlPlayableAsset");
                pstr(p, "1122628161"); // sourceGameObject.exposedName (PropertyName aligned string)
                ppptr(p, 0, 0);        // sourceGameObject.defaultValue
                ppptr(p, 0, 0);        // prefabGameObject
                pu8(p, 1); pzeros(p, 3); // updateParticle = true
                pu32(p, 6639u);          // particleRandomSeed
                pu8(p, 1); pzeros(p, 3); // updateDirector = true
                pu8(p, 1); pzeros(p, 3); // updateITimeControl = true
                pu8(p, 1); pzeros(p, 3); // searchHierarchy = true
                pu8(p, 1); pzeros(p, 3); // active = true
                pi32(p, 2);              // postPlayback = Revert
                pi32(p, 0);              // directorOnClipEnd = Pause
                objs.push_back({520, 114, std::move(p)});
            }
            // ControlTrack #511 -> clip [0.5, 1.5) referencing ControlPlayableAsset #520
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 13); pstr(p, "Control Track");
                pu8(p, 0); pzeros(p, 3);
                pu32(p, 1u);
                pf64(p, 0.5); pf64(p, 0.0); ppptr(p, 0, 520); pf64(p, 1.0); pf64(p, 1.0);
                objs.push_back({511, 114, std::move(p)});
            }
            // AudioPlayableAsset #530 -> AudioClip #350
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 16); pstr(p, "AudioPlayableAsset");
                ppptr(p, 0, 350);
                pu8(p, 0); pzeros(p, 3);
                objs.push_back({530, 114, std::move(p)});
            }
            // AudioTrack #512 -> clip [0.5, 1.0) referencing AudioPlayableAsset #530
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 15); pstr(p, "Audio Track");
                pu8(p, 0); pzeros(p, 3);
                pu32(p, 1u);
                pf64(p, 0.5); pf64(p, 0.0); ppptr(p, 0, 530); pf64(p, 0.5); pf64(p, 1.0);
                objs.push_back({512, 114, std::move(p)});
            }
            // Main TimelineAsset #500 -> [510, 511, 512] (max end = 1.5s from ControlTrack!)
            {
                std::vector<uint8_t> p;
                ppptr(p, 0, 0); pu8(p, 1); pzeros(p, 3);
                ppptr(p, 0, 11); pstr(p, "CutInTimeline");
                pu32(p, 3u);
                ppptr(p, 0, 510); ppptr(p, 0, 511); ppptr(p, 0, 512);
                pf64(p, 0.0); pi32(p, 0);
                objs.push_back({500, 114, std::move(p)});
            }

            std::vector<int32_t> type_cids;
            std::unordered_map<int32_t, int32_t> cid_to_tidx;
            for (const auto& o : objs) {
                if (!cid_to_tidx.count(o.cid)) {
                    cid_to_tidx[o.cid] = static_cast<int32_t>(type_cids.size());
                    type_cids.push_back(o.cid);
                }
            }
            std::vector<uint8_t> data_blob;
            std::vector<uint64_t> offsets;
            for (const auto& o : objs) {
                while ((data_blob.size() % 8u) != 0u) data_blob.push_back(0u);
                offsets.push_back(data_blob.size());
                data_blob.insert(data_blob.end(), o.payload.begin(), o.payload.end());
            }
            std::vector<uint8_t> meta;
            pcstr(meta, "6000.0.48f1");
            pi32(meta, 19); pu8(meta, 0);
            pu32(meta, static_cast<uint32_t>(type_cids.size()));
            for (int32_t cid : type_cids) {
                pi32(meta, cid); pu8(meta, 0); pu16(meta, 0xFFFFu);
                if (cid == 114) pzeros(meta, 16u);
                pzeros(meta, 16u);
            }
            pu32(meta, static_cast<uint32_t>(objs.size()));
            while ((meta.size() % 4u) != 0u) pu8(meta, 0);
            for (size_t i = 0; i < objs.size(); ++i) {
                pi64(meta, objs[i].pid); pu64(meta, offsets[i]);
                pu32(meta, static_cast<uint32_t>(objs[i].payload.size()));
                pi32(meta, cid_to_tidx[objs[i].cid]);
            }
            pu32(meta, 0u); pu32(meta, 0u);
            const uint64_t data_off = 48u + meta.size();
            const uint64_t total_sz = data_off + data_blob.size();
            std::vector<uint8_t> sf_bytes;
            pbe32(sf_bytes, 0u); pbe32(sf_bytes, 0u); pbe32(sf_bytes, 22u); pbe32(sf_bytes, 0u);
            pu8(sf_bytes, 0u); pzeros(sf_bytes, 3u);
            pbe32(sf_bytes, static_cast<uint32_t>(meta.size()));
            pbe64(sf_bytes, total_sz); pbe64(sf_bytes, data_off); pbe64(sf_bytes, 0u);
            sf_bytes.insert(sf_bytes.end(), meta.begin(), meta.end());
            sf_bytes.insert(sf_bytes.end(), data_blob.begin(), data_blob.end());

            const auto tmp_dir =
                std::filesystem::temp_directory_path() / "proscenia_test_timeline_control";
            std::error_code ec;
            std::filesystem::remove_all(tmp_dir, ec);
            std::filesystem::create_directories(tmp_dir, ec);
            {
                std::ofstream ofs(tmp_dir / "level0", std::ios::binary);
                ofs.write(reinterpret_cast<const char*>(sf_bytes.data()),
                          static_cast<std::streamsize>(sf_bytes.size()));
            }

            proscenia::AssetDatabase assets(tmp_dir.string());
            proscenia::UnityObjectBridge bridge;
            int audio_play_count = 0;
            std::string last_audio_clip;
            bridge.set_audio_play_callback(
                [&](const proscenia::NativeAssetObject&, const proscenia::NativeAssetObject& clip,
                    bool, float, bool) {
                    ++audio_play_count;
                    last_audio_clip = clip.name_utf8;
                });
            PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
            PROSCENIA_EXPECT(bridge.materialize_scene(host, "level0") >= 1u);

            const auto* root_go = bridge.find_go_by_name("CutInRoot");
            const auto* banner_go = bridge.find_go_by_name("Banner");
            const auto* glass_go = bridge.find_go_by_name("GlassVfx");
            const auto* sub_go = bridge.find_go_by_name("SubTarget");
            PROSCENIA_EXPECT(root_go && banner_go && glass_go && sub_go);
            PROSCENIA_EXPECT(banner_go->transform && sub_go->transform);

            const proscenia::NativeAssetObject* pd_nat = nullptr;
            const proscenia::NativeAssetObject* sr_nat = nullptr;
            for (const auto* c : root_go->components) {
                if (c && c->class_id == 320) pd_nat = c;
            }
            for (const auto* c : banner_go->components) {
                if (c && c->class_id == 212) sr_nat = c;
            }
            PROSCENIA_EXPECT(pd_nat && sr_nat);

            // 1. PropertyNameUtils + PlayableDirector.GetReferenceValue resolve exposed ref "1122628161" -> GlassVfx.
            const std::u16string exp_u16 = u"1122628161";
            struct SpanW { const void* begin; int32_t len; } sw{exp_u16.data(), static_cast<int32_t>(exp_u16.size())};
            int32_t prop_id = 0;
            proscenia_value_t pn_args[2]{};
            pn_args[0].kind = PROSCENIA_VAL_PTR; pn_args[0].as.ptr = &sw;
            pn_args[1].kind = PROSCENIA_VAL_PTR; pn_args[1].as.ptr = &prop_id;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.PropertyNameUtils::PropertyNameFromString_Injected",
                                 2, pn_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(prop_id == static_cast<int32_t>(crc32("1122628161")));

            uint8_t id_valid = 0;
            proscenia_value_t ref_args[3]{};
            ref_args[0].kind = PROSCENIA_VAL_PTR;
            ref_args[0].as.ptr = const_cast<proscenia::NativeAssetObject*>(pd_nat);
            ref_args[1].kind = PROSCENIA_VAL_PTR; ref_args[1].as.ptr = &prop_id;
            ref_args[2].kind = PROSCENIA_VAL_PTR; ref_args[2].as.ptr = &id_valid;
            proscenia_value_t ref_res{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Playables.PlayableDirector::GetReferenceValue",
                                 3, ref_args, &ref_res, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(id_valid == 1u);
            PROSCENIA_EXPECT(ref_res.kind == PROSCENIA_VAL_OBJECT &&
                             ref_res.as.obj != PROSCENIA_VM_HANDLE_NULL);

            // 2. PlayableGraph::Play resolves full 1.5s duration from ControlTrack (not hardcoded 0.25s!).
            struct GraphHandle { void* handle; uint32_t ver; uint32_t pad; } gh{
                const_cast<proscenia::NativeAssetObject*>(pd_nat), 1u, 0u};
            proscenia_value_t gh_arg{};
            gh_arg.kind = PROSCENIA_VAL_PTR; gh_arg.as.ptr = &gh;
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Playables.PlayableGraph::Play_Injected", 1,
                                 &gh_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(pd_nat->pd_state == 1);
            PROSCENIA_EXPECT_NEAR(static_cast<float>(pd_nat->pd_duration), 1.5f, 1e-4f);
            // Frame 0: m_InfiniteClipOffsetPosition (-48,-14.5,0) + curve(4,0,0) = (-44,-14.5,0)!
            PROSCENIA_EXPECT_NEAR(banner_go->transform->local_position.x, -44.0f, 1e-3f);
            PROSCENIA_EXPECT_NEAR(banner_go->transform->local_position.y, -14.5f, 1e-3f);
            PROSCENIA_EXPECT(!glass_go->active_self); // Before ControlTrack clip [0.5, 1.5)
            PROSCENIA_EXPECT(audio_play_count == 0);

            // 3. Advance to t = 1.0s (61 ticks at 1/60s):
            //    - Banner reaches offset (-48,-14.5,0) and MaterialProperty _Tick reaches 1.0!
            //    - ControlTrack activates GlassVfx AND drives nested SubTarget (sub_t=0.5 -> scale=2.0)!
            //    - AudioTrack fires Crack_01 once!
            for (int f = 0; f < 61; ++f) {
                bridge.tick_behaviour_update(host);
            }
            PROSCENIA_EXPECT(pd_nat->pd_state == 1); // Still playing at t=1.0s < 1.5s!
            PROSCENIA_EXPECT_NEAR(banner_go->transform->local_position.x, -48.0f, 0.1f);
            PROSCENIA_EXPECT_NEAR(banner_go->transform->local_position.y, -14.5f, 0.1f);
            auto tick_val = bridge.get_renderer_float(sr_nat, "_Tick");
            PROSCENIA_EXPECT(tick_val.has_value());
            PROSCENIA_EXPECT_NEAR(tick_val.value(), 1.0f, 0.05f);
            PROSCENIA_EXPECT(glass_go->active_self);
            PROSCENIA_EXPECT_NEAR(sub_go->transform->local_scale.x, 2.0f, 0.1f);
            PROSCENIA_EXPECT(audio_play_count == 1 && last_audio_clip == "Crack_01");

            // 4. Advance past t = 1.5s (35 more ticks): stops, ControlTrack reverts GlassVfx to inactive.
            for (int f = 0; f < 35; ++f) {
                bridge.tick_behaviour_update(host);
            }
            PROSCENIA_EXPECT(pd_nat->pd_state == 0 && pd_nat->pd_done);
            PROSCENIA_EXPECT(!glass_go->active_self);
            PROSCENIA_EXPECT(audio_play_count == 1);

            s_cached_ptrs2 = nullptr;
            s_asm_map2 = nullptr;
            bridge.release_all(host);
            runtime.shutdown();
            host->vtable = orig_vt;
            host->vtable->destroy(host);
            std::filesystem::remove_all(tmp_dir, ec);
        });

    proscenia::test::register_test("script_abi.camera_screen_point_to_ray_and_rotated_transform_trs", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t core_asm = PROSCENIA_VM_HANDLE_NULL;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(
                             host, "UnityEngine.CoreModule", nullptr, 0, &core_asm, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        proscenia_vm_class_t cls_tr = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, core_asm, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, core_asm, "UnityEngine", "Transform",
                                                       &cls_tr) == PROSCENIA_SCRIPT_OK);

        static std::unordered_map<proscenia_vm_object_t, void*> s_cached_ptrs;
        s_cached_ptrs.clear();
        const auto* orig_vt = host->vtable;
        proscenia_script_host_vtable_t patched_vt = *orig_vt;
        patched_vt.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                      const char* name, void* ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0) s_cached_ptrs[obj] = ptr;
            return PROSCENIA_SCRIPT_OK;
        };
        patched_vt.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                      const char* name,
                                      void** out_ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0 && out_ptr) {
                auto it = s_cached_ptrs.find(obj);
                *out_ptr = (it != s_cached_ptrs.end()) ? it->second : nullptr;
                return PROSCENIA_SCRIPT_OK;
            }
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        };
        host->vtable = &patched_vt;

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, core_asm).has_value());

        auto make_nat = [&](const char* name, int32_t cid) -> proscenia::NativeAssetObject* {
            proscenia_vm_object_t obj = 0;
            PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &obj, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            proscenia_value_t args[2]{};
            args[0].kind = PROSCENIA_VAL_OBJECT;
            args[0].as.obj = obj;
            args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            args[1].as.utf8 = {name, std::strlen(name)};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.GameObject::Internal_CreateGameObject", 2, args,
                                 nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
            void* raw = nullptr;
            (void)host->vtable->get_field_ptr(host, obj, "m_CachedPtr", &raw);
            auto* nat = bridge.find_native_mut(raw);
            if (nat) nat->class_id = cid;
            return nat;
        };

        // 1. Orthographic Camera::ScreenPointToRay_Injected (position, orthoSize, nearClip, rect).
        bridge.set_screen_size(2560, 1440);
        auto* cam_go = make_nat("OrthoCam", 1);
        auto* cam_tr = make_nat("OrthoCamTr", 4);
        auto* cam_nat = make_nat("OrthoCamComp", 20);
        cam_tr->owner_go = cam_go;
        cam_tr->local_position = proscenia::Vec3{2.0f, -1.0f, -10.0f};
        cam_go->transform = cam_tr;
        cam_nat->owner_go = cam_go;
        cam_nat->cam_ortho = true;
        cam_nat->cam_ortho_size = 7.2f;
        cam_nat->cam_near = 0.3f;
        cam_go->components.push_back(cam_nat);

        proscenia::Vec2 sp_center{1280.0f, 720.0f};
        float ray[6]{};
        proscenia_value_t ray_args[4]{};
        ray_args[0].kind = PROSCENIA_VAL_PTR; ray_args[0].as.ptr = cam_nat;
        ray_args[1].kind = PROSCENIA_VAL_PTR; ray_args[1].as.ptr = &sp_center;
        ray_args[2].kind = PROSCENIA_VAL_I32; ray_args[2].as.i32 = 2; // Mono
        ray_args[3].kind = PROSCENIA_VAL_PTR; ray_args[3].as.ptr = ray;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::ScreenPointToRay_Injected", 4, ray_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(ray[0], 2.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[1], -1.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[2], -9.7f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[3], 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(ray[4], 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(ray[5], 1.0f, 1e-4f);

        // Off-center screen point (vx=0.75, vy=0.25) -> ndc=(+0.5, -0.5), half_w=12.8, half_h=7.2.
        proscenia::Vec2 sp_off{2560.0f * 0.75f, 1440.0f * 0.25f};
        ray_args[1].as.ptr = &sp_off;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::ScreenPointToRay_Injected", 4, ray_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(ray[0], 2.0f + 6.4f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(ray[1], -1.0f - 3.6f, 1e-2f);
        PROSCENIA_EXPECT_NEAR(ray[2], -9.7f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[5], 1.0f, 1e-4f);

        // Rotated camera (+90 deg around Y): fwd=(1,0,0), right=(0,0,-1), up=(0,1,0).
        const float s45 = std::sqrt(0.5f);
        cam_tr->local_rotation = proscenia::Quat{0.0f, s45, 0.0f, s45};
        ray_args[1].as.ptr = &sp_center;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::ScreenPointToRay_Injected", 4, ray_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(ray[0], 2.3f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[1], -1.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[2], -10.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[3], 1.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(ray[4], 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(ray[5], 0.0f, 1e-4f);
        cam_tr->local_rotation = proscenia::Quat::identity();

        // 2. Perspective Camera::ScreenPointToRay_Injected (fov=90, aspect=16/9, sub-rect).
        bridge.set_screen_size(1280, 720);
        cam_nat->cam_ortho = false;
        cam_nat->cam_fov = 90.0f;
        cam_tr->local_position = proscenia::Vec3{1.0f, 2.0f, -5.0f};
        proscenia::Vec2 sp_top{640.0f, 720.0f};
        ray_args[1].as.ptr = &sp_top;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::ScreenPointToRay_Injected", 4, ray_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(ray[0], 1.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[1], 2.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[2], -5.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[3], 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(ray[4], s45, 1e-3f);
        PROSCENIA_EXPECT_NEAR(ray[5], s45, 1e-3f);

        // Sub-viewport cam_rect (0.25, 0.25, 0.5, 0.5): screen center maps to viewport (0.5, 0.5).
        cam_nat->cam_rect = proscenia::Rect{0.25f, 0.25f, 0.5f, 0.5f};
        proscenia::Vec2 sp_mid_hd{640.0f, 360.0f};
        ray_args[1].as.ptr = &sp_mid_hd;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::ScreenPointToRay_Injected", 4, ray_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(ray[3], 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(ray[4], 0.0f, 1e-4f);
        PROSCENIA_EXPECT_NEAR(ray[5], 1.0f, 1e-4f);
        cam_nat->cam_rect = proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f};

        // 3. Rotated 3D Transform hierarchy: TransformPoint / InverseTransformPoint / rotation.
        auto* p_go = make_nat("RotParent", 1);
        auto* p_tr = make_nat("RotParentTr", 4);
        p_tr->owner_go = p_go;
        p_tr->local_position = proscenia::Vec3{10.0f, 0.0f, 0.0f};
        p_tr->local_rotation = proscenia::Quat{0.0f, 0.0f, s45, s45}; // +90 deg Z
        p_tr->local_scale = proscenia::Vec3{2.0f, 2.0f, 2.0f};
        p_go->transform = p_tr;

        auto* c_go = make_nat("RotChild", 1);
        auto* c_tr = make_nat("RotChildTr", 4);
        c_tr->owner_go = c_go;
        c_tr->parent = p_tr;
        c_tr->local_position = proscenia::Vec3{3.0f, 0.0f, 0.0f};
        c_go->transform = c_tr;
        p_tr->children.push_back(c_tr);

        proscenia::Vec3 c_local{1.0f, 0.0f, 0.0f};
        proscenia::Vec3 c_world{};
        proscenia::Vec3 c_back{};
        proscenia_value_t tp_args[3]{};
        tp_args[0].kind = PROSCENIA_VAL_PTR; tp_args[0].as.ptr = c_tr;
        tp_args[1].kind = PROSCENIA_VAL_PTR; tp_args[1].as.ptr = &c_local;
        tp_args[2].kind = PROSCENIA_VAL_PTR; tp_args[2].as.ptr = &c_world;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::TransformPoint_Injected", 3, tp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        // (10, 0, 0) + rotZ(90) * (2 * (3 + 1), 0, 0) = (10, 8, 0).
        PROSCENIA_EXPECT_NEAR(c_world.x, 10.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(c_world.y, 8.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(c_world.z, 0.0f, 1e-3f);

        tp_args[1].as.ptr = &c_world;
        tp_args[2].as.ptr = &c_back;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::InverseTransformPoint_Injected", 3,
                             tp_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(c_back.x, 1.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(c_back.y, 0.0f, 1e-3f);
        PROSCENIA_EXPECT_NEAR(c_back.z, 0.0f, 1e-3f);

        proscenia::Quat c_rot{};
        proscenia_value_t qr_args[2]{};
        qr_args[0].kind = PROSCENIA_VAL_PTR; qr_args[0].as.ptr = c_tr;
        qr_args[1].kind = PROSCENIA_VAL_PTR; qr_args[1].as.ptr = &c_rot;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::get_rotation_Injected", 2, qr_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(c_rot.z, s45, 1e-3f);
        PROSCENIA_EXPECT_NEAR(c_rot.w, s45, 1e-3f);

        // 4. End-to-end ScreenSpaceCamera rotated RectTransform raycast -> InverseTransformPoint.
        bridge.set_screen_size(2560, 1440);
        cam_nat->cam_ortho = true;
        cam_nat->cam_ortho_size = 7.2f;
        cam_nat->cam_near = 0.3f;
        cam_tr->local_position = proscenia::Vec3{0.0f, 0.0f, -10.0f};
        cam_tr->local_rotation = proscenia::Quat::identity();

        auto* cv_go = make_nat("DebateCanvas", 1);
        auto* cv_rt = make_nat("DebateCanvasRT", 224);
        auto* cv_comp = make_nat("DebateCanvasComp", 223);
        auto* cv_sc = make_nat("DebateCanvasScaler", 114);
        cv_rt->owner_go = cv_go;
        cv_go->transform = cv_rt;
        cv_comp->owner_go = cv_go;
        cv_comp->canvas_render_mode = 1; // ScreenSpaceCamera
        cv_comp->canvas_world_camera = cam_nat;
        cv_comp->canvas_plane_distance = 100.0f;
        cv_sc->owner_go = cv_go;
        cv_sc->canvas_scale_mode = 1;
        cv_sc->canvas_ref_resolution = proscenia::Vec2{2560.0f, 1440.0f};
        cv_sc->canvas_match_wh = 0.5f;
        cv_go->components.push_back(cv_rt);
        cv_go->components.push_back(cv_comp);
        cv_go->components.push_back(cv_sc);

        const float rad10 = 10.0f * (3.14159265358979323846f / 180.0f);
        auto* wrap_go = make_nat("Wrapper", 1);
        auto* wrap_rt = make_nat("WrapperRT", 224);
        wrap_rt->owner_go = wrap_go;
        wrap_rt->parent = cv_rt;
        wrap_rt->anchor_min = proscenia::Vec2{0.5f, 0.5f};
        wrap_rt->anchor_max = proscenia::Vec2{0.5f, 0.5f};
        wrap_rt->pivot = proscenia::Vec2{0.5f, 0.5f};
        wrap_rt->local_rotation = proscenia::Quat{0.0f, 0.0f, std::sin(rad10 * 0.5f),
                                                  std::cos(rad10 * 0.5f)};
        wrap_go->transform = wrap_rt;
        cv_rt->children.push_back(wrap_rt);

        auto* lbl_go = make_nat("DebateLabel", 1);
        auto* lbl_rt = make_nat("DebateLabelRT", 224);
        lbl_rt->owner_go = lbl_go;
        lbl_rt->parent = wrap_rt;
        lbl_rt->anchor_min = proscenia::Vec2{0.5f, 0.5f};
        lbl_rt->anchor_max = proscenia::Vec2{0.5f, 0.5f};
        lbl_rt->pivot = proscenia::Vec2{0.5f, 0.5f};
        lbl_rt->anchored_position = proscenia::Vec2{200.0f, -150.0f};
        lbl_go->transform = lbl_rt;
        wrap_rt->children.push_back(lbl_rt);

        // Project a known local point on DebateLabel to world -> screen -> ScreenPointToRay ->
        // plane hit -> InverseTransformPoint, verifying exact local-space recovery.
        proscenia::Vec3 target_local{180.0f, 40.0f, 0.0f};
        proscenia::Vec3 target_world{};
        tp_args[0].as.ptr = lbl_rt;
        tp_args[1].as.ptr = &target_local;
        tp_args[2].as.ptr = &target_world;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::TransformPoint_Injected", 3, tp_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        proscenia::Vec3 screen_pt{};
        proscenia_value_t ws_args[3]{};
        ws_args[0].kind = PROSCENIA_VAL_PTR; ws_args[0].as.ptr = cam_nat;
        ws_args[1].kind = PROSCENIA_VAL_PTR; ws_args[1].as.ptr = &target_world;
        ws_args[2].kind = PROSCENIA_VAL_PTR; ws_args[2].as.ptr = &screen_pt;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::WorldToScreenPoint_Injected", 3, ws_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        proscenia::Vec2 sp_hit{screen_pt.x, screen_pt.y};
        ray_args[1].as.ptr = &sp_hit;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Camera::ScreenPointToRay_Injected", 4, ray_args,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        // Ray is parallel to +Z; plane is at Z = target_world.z (= 90.0f > ray[2] = -9.7f).
        const float enter = (target_world.z - ray[2]) / ray[5];
        PROSCENIA_EXPECT(enter > 0.0f);
        proscenia::Vec3 hit_world{ray[0] + ray[3] * enter, ray[1] + ray[4] * enter,
                                  ray[2] + ray[5] * enter};
        proscenia::Vec3 recovered_local{};
        tp_args[0].as.ptr = lbl_rt;
        tp_args[1].as.ptr = &hit_world;
        tp_args[2].as.ptr = &recovered_local;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Transform::InverseTransformPoint_Injected", 3,
                             tp_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT_NEAR(recovered_local.x, target_local.x, 1e-2f);
        PROSCENIA_EXPECT_NEAR(recovered_local.y, target_local.y, 1e-2f);
        PROSCENIA_EXPECT_NEAR(recovered_local.z, 0.0f, 1e-2f);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.application_quit_and_exit_code", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t core_asm = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &core_asm, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, core_asm).has_value());
        PROSCENIA_EXPECT(!bridge.quit_requested());
        PROSCENIA_EXPECT(bridge.quit_exit_code() == 0);

        // 0-arg Application.Quit() sets quit_requested with exitCode=0.
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Application::Quit", 0u,
                                                    nullptr, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(bridge.quit_requested());
        PROSCENIA_EXPECT(bridge.quit_exit_code() == 0);

        bridge.clear_quit_requested();
        PROSCENIA_EXPECT(!bridge.quit_requested());
        PROSCENIA_EXPECT(bridge.quit_exit_code() == 0);

        // 1-arg Application.Quit(int exitCode) records the requested exit code.
        proscenia_value_t code_arg{};
        code_arg.kind = PROSCENIA_VAL_I32;
        code_arg.as.i32 = 42;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Application::Quit", 1u,
                                                    &code_arg, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(bridge.quit_requested());
        PROSCENIA_EXPECT(bridge.quit_exit_code() == 42);

        bridge.clear_quit_requested();
        code_arg.as.i32 = 7;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Application::Quit(System.Int32)", 1u, &code_arg,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(bridge.quit_requested());
        PROSCENIA_EXPECT(bridge.quit_exit_code() == 7);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.mouse_button_mirrors_keycode_and_liveness", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t core_asm = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &core_asm, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, core_asm, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);

        static std::unordered_map<proscenia_vm_object_t, void*> s_cached;
        s_cached.clear();
        const proscenia_script_host_vtable_t* orig_vt = host->vtable;
        proscenia_script_host_vtable_t patched_vt = *orig_vt;
        patched_vt.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                      const char* name, void* ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0) {
                s_cached[obj] = ptr;
                return PROSCENIA_SCRIPT_OK;
            }
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        };
        patched_vt.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                      const char* name,
                                      void** out_ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0 && out_ptr) {
                auto it = s_cached.find(obj);
                *out_ptr = (it != s_cached.end()) ? it->second : nullptr;
                return PROSCENIA_SCRIPT_OK;
            }
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        };
        host->vtable = &patched_vt;

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, core_asm).has_value());

        // Object liveness checks: null and foreign pointers are never alive.
        proscenia::NativeAssetObject foreign{};
        PROSCENIA_EXPECT(!bridge.is_object_alive(nullptr));
        PROSCENIA_EXPECT(!bridge.is_object_alive(&foreign));

        // Create a real GameObject through the icall and verify liveness transitions on destroy.
        proscenia_vm_object_t go_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t create_args[2]{};
        create_args[0].kind = PROSCENIA_VAL_OBJECT;
        create_args[0].as.obj = go_obj;
        create_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        create_args[1].as.utf8 = {"HoverTarget", 11};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_CreateGameObject", 2u,
                             create_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        const auto* go_nat = bridge.find_go_by_name("HoverTarget");
        PROSCENIA_EXPECT(go_nat != nullptr);
        PROSCENIA_EXPECT(bridge.is_object_alive(go_nat));

        proscenia_value_t destroy_arg{};
        destroy_arg.kind = PROSCENIA_VAL_PTR;
        destroy_arg.as.ptr = const_cast<proscenia::NativeAssetObject*>(go_nat);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(host, "UnityEngine.Object::DestroyImmediate",
                                                    1u, &destroy_arg, nullptr,
                                                    nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(!bridge.is_object_alive(go_nat));

        // Mouse button 0 down/hold/up mirrors KeyCode.Mouse0 (323).
        auto query_bool_i32 = [&](const char* icall, int32_t arg) -> bool {
            proscenia_value_t v{};
            v.kind = PROSCENIA_VAL_I32;
            v.as.i32 = arg;
            proscenia_value_t r{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(host, icall, 1u, &v, &r, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(r.kind == PROSCENIA_VAL_BOOL);
            return r.as.b != 0u;
        };

        bridge.set_mouse_button(0, true);
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButtonDown", 0));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButton", 0));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButtonUp", 0));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyDownInt", 323));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyInt", 323));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetKeyUpInt", 323));

        bridge.end_input_frame();
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButtonDown", 0));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButton", 0));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetKeyDownInt", 323));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyInt", 323));

        bridge.set_mouse_button(0, false);
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButton", 0));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButtonUp", 0));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetKeyInt", 323));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyUpInt", 323));

        bridge.end_input_frame();
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButtonUp", 0));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetKeyUpInt", 323));

        // Right mouse button (1) mirrors KeyCode.Mouse1 (324).
        bridge.set_mouse_button(1, true);
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyDownInt", 324));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyInt", 324));
        bridge.set_mouse_button(1, false);
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyUpInt", 324));
        bridge.end_input_frame();

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.native_input_empty_flush_and_scroll_reset", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t core_asm = 0;
        proscenia_vm_assembly_t input_asm = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &core_asm, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.InputModule", nullptr,
                                                           0, &input_asm, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_nis = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(
                             host, input_asm, "UnityEngineInternal.Input", "NativeInputSystem",
                             &cls_nis) == PROSCENIA_SCRIPT_OK);

        struct CapturedUpdate {
            int32_t update_type = -1;
            int32_t event_count = -1;
            int32_t size_in_bytes = -1;
            uint16_t buttons = 0;
            uint16_t click_count = 0;
            float scroll_y = 0.0f;
            uint8_t key_byte0 = 0;
        };
        struct MockNisCapture {
            int devices_discovered = 0;
            int before_updates = 0;
            std::vector<CapturedUpdate> updates;
        };
        static MockNisCapture s_cap;
        s_cap = {};

        auto on_dev = [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t argc,
                         const proscenia_value_t*, proscenia_value_t*,
                         void*) -> proscenia_script_status_t {
            if (argc == 2u) ++s_cap.devices_discovered;
            return PROSCENIA_SCRIPT_OK;
        };
        auto on_before = [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                            const proscenia_value_t*, proscenia_value_t*,
                            void*) -> proscenia_script_status_t {
            ++s_cap.before_updates;
            return PROSCENIA_SCRIPT_OK;
        };
        auto on_upd = [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t argc,
                         const proscenia_value_t* argv, proscenia_value_t*,
                         void*) -> proscenia_script_status_t {
            if (argc >= 2u && argv[1].kind == PROSCENIA_VAL_PTR && argv[1].as.ptr) {
                struct NativeEventBuf {
                    const uint8_t* event_buffer;
                    int32_t event_count;
                    int32_t size_in_bytes;
                    int32_t capacity_in_bytes;
                };
                const auto* nb = static_cast<const NativeEventBuf*>(argv[1].as.ptr);
                CapturedUpdate cu{};
                cu.update_type = argv[0].as.i32;
                cu.event_count = nb->event_count;
                cu.size_in_bytes = nb->size_in_bytes;
                if (nb->event_count > 0 && nb->event_buffer && nb->size_in_bytes >= 56) {
                    uint32_t fmt = 0;
                    std::memcpy(&fmt, nb->event_buffer + 20, sizeof(fmt));
                    if (fmt == 0x4D4F5553u) { // MOUS
                        std::memcpy(&cu.scroll_y, nb->event_buffer + 44, sizeof(cu.scroll_y));
                        std::memcpy(&cu.buttons, nb->event_buffer + 48, sizeof(cu.buttons));
                        std::memcpy(&cu.click_count, nb->event_buffer + 52, sizeof(cu.click_count));
                    } else if (fmt == 0x4B455953u) { // KEYS
                        cu.key_byte0 = nb->event_buffer[24];
                    }
                } else if (nb->event_count > 0 && nb->event_buffer && nb->size_in_bytes >= 40) {
                    uint32_t fmt = 0;
                    std::memcpy(&fmt, nb->event_buffer + 20, sizeof(fmt));
                    if (fmt == 0x4B455953u) { // KEYS
                        cu.key_byte0 = nb->event_buffer[24];
                    }
                }
                s_cap.updates.push_back(cu);
            }
            return PROSCENIA_SCRIPT_OK;
        };

        proscenia_vm_method_t m_dev = 0, m_before = 0, m_upd = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_method(host, cls_nis, "NotifyDeviceDiscovered", 2u,
                                                        on_dev, nullptr,
                                                        &m_dev) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(host, cls_nis, "NotifyBeforeUpdate", 1u,
                                                        on_before, nullptr,
                                                        &m_before) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(host, cls_nis, "NotifyUpdate", 2u, on_upd,
                                                        nullptr, &m_upd) == PROSCENIA_SCRIPT_OK);

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, core_asm).has_value());

        static proscenia_vm_assembly_t s_input_asm = 0;
        s_input_asm = input_asm;
        const proscenia_script_host_vtable_t* orig_vt = host->vtable;
        proscenia_script_host_vtable_t patched_vt = *orig_vt;
        static proscenia_script_status_t (*s_orig_load_asm)(
            proscenia_script_host_t*, const char*, const uint8_t*, size_t,
            proscenia_vm_assembly_t*, proscenia_error_buf_t*) = nullptr;
        s_orig_load_asm = orig_vt->load_assembly_bytes;
        patched_vt.load_assembly_bytes = [](proscenia_script_host_t* h, const char* name,
                                            const uint8_t* bytes, size_t len,
                                            proscenia_vm_assembly_t* out_asm,
                                            proscenia_error_buf_t* err) {
            if (name && std::strcmp(name, "UnityEngine.InputModule") == 0 && out_asm) {
                *out_asm = s_input_asm;
                return PROSCENIA_SCRIPT_OK;
            }
            return s_orig_load_asm(h, name, bytes, len, out_asm, err);
        };
        patched_vt.create_string = [](proscenia_script_host_t*, proscenia_utf8_view_t,
                                      proscenia_vm_object_t* out_obj,
                                      proscenia_error_buf_t*) -> proscenia_script_status_t {
            static proscenia_vm_object_t next_str = 0x50000u;
            if (out_obj) *out_obj = next_str++;
            return PROSCENIA_SCRIPT_OK;
        };
        host->vtable = &patched_vt;

        proscenia_value_t cb_arg{};
        cb_arg.kind = PROSCENIA_VAL_BOOL;
        cb_arg.as.b = 1u;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host,
                             "UnityEngineInternal.Input.NativeInputSystem::"
                             "set_hasDeviceDiscoveredCallback",
                             1u, &cb_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

        // Getter icalls must NOT piggyback-pump NativeInputSystem.
        bridge.set_pointer_pos(100.0f, 200.0f);
        bridge.set_mouse_button(0, true);
        float mpos[3]{};
        proscenia_value_t mp_arg{};
        mp_arg.kind = PROSCENIA_VAL_PTR;
        mp_arg.as.ptr = mpos;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Input::get_mousePosition_Injected", 1u, &mp_arg,
                             nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(s_cap.devices_discovered == 0);
        PROSCENIA_EXPECT(s_cap.updates.empty());

        // Frame 1: Press -> discovers devices and sends 1 MouseState event.
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.devices_discovered == 2);
        PROSCENIA_EXPECT(s_cap.updates.size() == 1u);
        if (s_cap.updates.size() == 1u) {
            PROSCENIA_EXPECT(s_cap.updates[0].event_count == 1);
            PROSCENIA_EXPECT(s_cap.updates[0].size_in_bytes == 56);
            PROSCENIA_EXPECT(s_cap.updates[0].buttons == 1u);
            PROSCENIA_EXPECT(s_cap.updates[0].click_count == 1u);
        }
        bridge.end_input_frame();

        // Frame 2: Still held -> sends 0-event flush so InputSystem flips double-buffered state.
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 2u);
        if (s_cap.updates.size() == 2u) {
            PROSCENIA_EXPECT(s_cap.updates[1].event_count == 0);
            PROSCENIA_EXPECT(s_cap.updates[1].size_in_bytes == 0);
        }
        bridge.end_input_frame();

        // Frame 3: Still held -> no-op.
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 2u);
        bridge.end_input_frame();

        // Frame 4: Release -> sends 1 event (buttons=0, click_count=0).
        bridge.set_mouse_button(0, false);
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 3u);
        if (s_cap.updates.size() == 3u) {
            PROSCENIA_EXPECT(s_cap.updates[2].event_count == 1);
            PROSCENIA_EXPECT(s_cap.updates[2].buttons == 0u);
            PROSCENIA_EXPECT(s_cap.updates[2].click_count == 0u);
        }
        bridge.end_input_frame();

        // Frame 5: Post-release -> sends 0-event flush.
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 4u);
        if (s_cap.updates.size() == 4u) {
            PROSCENIA_EXPECT(s_cap.updates[3].event_count == 0);
        }
        bridge.end_input_frame();

        // Frame 6: Idle -> no-op.
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 4u);
        bridge.end_input_frame();

        // Scroll delta sends non-zero scroll, then resets to 0 on next frame, then 0-event flush.
        bridge.add_scroll_delta(0.0f, 2.0f);
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 5u);
        if (s_cap.updates.size() == 5u) {
            PROSCENIA_EXPECT(s_cap.updates[4].event_count == 1);
            PROSCENIA_EXPECT_NEAR(s_cap.updates[4].scroll_y, 2.0f, 1e-4f);
        }
        bridge.end_input_frame();

        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 6u);
        if (s_cap.updates.size() == 6u) {
            PROSCENIA_EXPECT(s_cap.updates[5].event_count == 1);
            PROSCENIA_EXPECT_NEAR(s_cap.updates[5].scroll_y, 0.0f, 1e-4f);
        }
        bridge.end_input_frame();

        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 7u);
        if (s_cap.updates.size() == 7u) {
            PROSCENIA_EXPECT(s_cap.updates[6].event_count == 0);
        }
        bridge.end_input_frame();

        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 7u);
        bridge.end_input_frame();

        // Space key press -> hold -> release follows the same 1-event / 0-event / no-op cycle.
        bridge.set_key(32, true);
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 8u);
        if (s_cap.updates.size() == 8u) {
            PROSCENIA_EXPECT(s_cap.updates[7].event_count == 1);
            PROSCENIA_EXPECT(s_cap.updates[7].key_byte0 == (1u << 1u)); // Key.Space == 1
        }
        bridge.end_input_frame();

        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 9u);
        if (s_cap.updates.size() == 9u) {
            PROSCENIA_EXPECT(s_cap.updates[8].event_count == 0);
        }
        bridge.end_input_frame();

        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 9u);
        bridge.end_input_frame();

        bridge.set_key(32, false);
        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 10u);
        if (s_cap.updates.size() == 10u) {
            PROSCENIA_EXPECT(s_cap.updates[9].event_count == 1);
            PROSCENIA_EXPECT(s_cap.updates[9].key_byte0 == 0u);
        }
        bridge.end_input_frame();

        bridge.pump_native_input(host);
        PROSCENIA_EXPECT(s_cap.updates.size() == 11u);
        if (s_cap.updates.size() == 11u) {
            PROSCENIA_EXPECT(s_cap.updates[10].event_count == 0);
        }
        PROSCENIA_EXPECT(s_cap.before_updates == static_cast<int>(s_cap.updates.size()));

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.release_all_keys_resets_focus_lost_input", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t core_asm = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &core_asm, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, core_asm).has_value());

        auto query_bool_i32 = [&](const char* icall, int32_t arg) -> bool {
            proscenia_value_t v{};
            v.kind = PROSCENIA_VAL_I32;
            v.as.i32 = arg;
            proscenia_value_t r{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(host, icall, 1u, &v, &r, nullptr) ==
                             PROSCENIA_SCRIPT_OK);
            PROSCENIA_EXPECT(r.kind == PROSCENIA_VAL_BOOL);
            return r.as.b != 0u;
        };

        bridge.set_key(32, true);
        bridge.set_mouse_button(0, true);
        bridge.set_mouse_button(1, true);
        bridge.end_input_frame();

        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyInt", 32));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButton", 0));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButton", 1));

        // Simulate focus loss: release mouse buttons and all held keys.
        bridge.set_mouse_button(0, false);
        bridge.set_mouse_button(1, false);
        bridge.set_mouse_button(2, false);
        bridge.release_all_keys();

        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetKeyInt", 32));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyUpInt", 32));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButton", 0));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButtonUp", 0));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetKeyInt", 323));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyUpInt", 323));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButton", 1));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButtonUp", 1));

        bridge.end_input_frame();
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetKeyUpInt", 32));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButtonUp", 0));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButtonUp", 1));

        // Also ensure release_all_keys alone keeps mouse_held in sync when KeyCode.Mouse0 is held.
        bridge.set_mouse_button(0, true);
        bridge.end_input_frame();
        bridge.release_all_keys();
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetMouseButton", 0));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetMouseButtonUp", 0));
        PROSCENIA_EXPECT(!query_bool_i32("UnityEngine.Input::GetKeyInt", 323));
        PROSCENIA_EXPECT(query_bool_i32("UnityEngine.Input::GetKeyUpInt", 323));

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.event_system_selection_only_on_down_and_clear", [] {
        proscenia_script_host_t* host = nullptr;
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        PROSCENIA_EXPECT(runtime.initialize(proscenia::RuntimeConfig{}).has_value());

        proscenia_vm_assembly_t core_asm = 0;
        proscenia_vm_assembly_t ui_asm = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &core_asm, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.UI", nullptr, 0,
                                                           &ui_asm, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = 0;
        proscenia_vm_class_t cls_es = 0;
        proscenia_vm_class_t cls_btn = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, core_asm, "UnityEngine", "GameObject",
                                                       &cls_go) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, ui_asm, "UnityEngine.EventSystems",
                                                       "EventSystem",
                                                       &cls_es) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_class(host, ui_asm, "UnityEngine.UI", "Button",
                                                       &cls_btn) == PROSCENIA_SCRIPT_OK);

        static std::unordered_map<proscenia_vm_object_t, void*> s_cached;
        static proscenia_vm_assembly_t s_ui_asm = 0;
        static proscenia_vm_object_t s_ev_sys = 0;
        static proscenia_vm_object_t s_selected = 0;
        static std::vector<proscenia_vm_object_t> s_set_sel_calls;
        s_cached.clear();
        s_ui_asm = ui_asm;
        s_selected = 0;
        s_set_sel_calls.clear();

        const proscenia_script_host_vtable_t* orig_vt = host->vtable;
        static proscenia_script_status_t (*s_orig_load_asm2)(
            proscenia_script_host_t*, const char*, const uint8_t*, size_t,
            proscenia_vm_assembly_t*, proscenia_error_buf_t*) = nullptr;
        s_orig_load_asm2 = orig_vt->load_assembly_bytes;
        proscenia_script_host_vtable_t patched_vt = *orig_vt;
        patched_vt.load_assembly_bytes = [](proscenia_script_host_t* h, const char* name,
                                            const uint8_t* bytes, size_t len,
                                            proscenia_vm_assembly_t* out_asm,
                                            proscenia_error_buf_t* err) {
            if (name && std::strcmp(name, "UnityEngine.UI") == 0 && out_asm) {
                *out_asm = s_ui_asm;
                return PROSCENIA_SCRIPT_OK;
            }
            return s_orig_load_asm2(h, name, bytes, len, out_asm, err);
        };
        patched_vt.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                      const char* name, void* ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0) {
                s_cached[obj] = ptr;
                return PROSCENIA_SCRIPT_OK;
            }
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        };
        patched_vt.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj,
                                      const char* name,
                                      void** out_ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0 && out_ptr) {
                auto it = s_cached.find(obj);
                *out_ptr = (it != s_cached.end()) ? it->second : nullptr;
                return PROSCENIA_SCRIPT_OK;
            }
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        };
        host->vtable = &patched_vt;

        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_es, &s_ev_sys, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_vm_method_t m_cur = 0, m_get_sel = 0, m_set_sel = 0;
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_es, "get_current", 0u,
                             [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t* out_res,
                                void*) -> proscenia_script_status_t {
                                 out_res->kind = PROSCENIA_VAL_OBJECT;
                                 out_res->as.obj = s_ev_sys;
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_cur) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_es, "get_currentSelectedGameObject", 0u,
                             [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t,
                                const proscenia_value_t*, proscenia_value_t* out_res,
                                void*) -> proscenia_script_status_t {
                                 out_res->kind = PROSCENIA_VAL_OBJECT;
                                 out_res->as.obj = s_selected;
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_get_sel) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(proscenia_mock_register_method(
                             host, cls_es, "SetSelectedGameObject", 1u,
                             [](proscenia_script_host_t*, proscenia_vm_object_t, uint32_t argc,
                                const proscenia_value_t* argv, proscenia_value_t*,
                                void*) -> proscenia_script_status_t {
                                 if (argc >= 1u) {
                                     s_selected = argv[0].as.obj;
                                     s_set_sel_calls.push_back(argv[0].as.obj);
                                 }
                                 return PROSCENIA_SCRIPT_OK;
                             },
                             nullptr, &m_set_sel) == PROSCENIA_SCRIPT_OK);

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, core_asm).has_value());

        proscenia_vm_object_t go_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_go, &go_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_value_t create_args[2]{};
        create_args[0].kind = PROSCENIA_VAL_OBJECT;
        create_args[0].as.obj = go_obj;
        create_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        create_args[1].as.utf8 = {"SelectableBtn", 13};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.GameObject::Internal_CreateGameObject", 2u,
                             create_args, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        auto* go_nat = const_cast<proscenia::NativeAssetObject*>(
            bridge.find_go_by_name("SelectableBtn"));
        PROSCENIA_EXPECT(go_nat != nullptr);

        proscenia_vm_object_t btn_obj = 0;
        PROSCENIA_EXPECT(host->vtable->create_object(host, cls_btn, &btn_obj, nullptr) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia_vm_gc_handle_t btn_gc = 0;
        PROSCENIA_EXPECT(host->vtable->retain_handle(host, btn_obj, 0, &btn_gc) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::NativeAssetObject btn_nat{};
        btn_nat.gc_handle = btn_gc;
        btn_nat.owner_go = go_nat;

        // Up and Click must NOT call SetSelectedGameObject.
        PROSCENIA_EXPECT(!bridge.invoke_pointer_handler(host, &btn_nat, nullptr, 0x04u));
        PROSCENIA_EXPECT(!bridge.invoke_pointer_handler(host, &btn_nat, nullptr, 0x08u));
        PROSCENIA_EXPECT(s_set_sel_calls.empty());

        // Down DOES call SetSelectedGameObject(hit_go_obj).
        PROSCENIA_EXPECT(!bridge.invoke_pointer_handler(host, &btn_nat, nullptr, 0x02u));
        PROSCENIA_EXPECT(s_set_sel_calls.size() == 1u);
        PROSCENIA_EXPECT(s_set_sel_calls[0] == go_obj);
        PROSCENIA_EXPECT(s_selected == go_obj);

        // only_if_inactive keeps selection while GameObject is alive and active.
        bridge.clear_event_system_selection(host, true);
        PROSCENIA_EXPECT(s_selected == go_obj);
        PROSCENIA_EXPECT(s_set_sel_calls.size() == 1u);

        // Deactivating GameObject causes only_if_inactive to clear selection to null.
        go_nat->active_self = false;
        bridge.clear_event_system_selection(host, true);
        PROSCENIA_EXPECT(s_selected == PROSCENIA_VM_HANDLE_NULL);
        PROSCENIA_EXPECT(s_set_sel_calls.size() == 2u);
        PROSCENIA_EXPECT(s_set_sel_calls[1] == PROSCENIA_VM_HANDLE_NULL);

        // Re-select active GO, then unconditional clear clears it; repeating is a no-op.
        go_nat->active_self = true;
        s_selected = go_obj;
        bridge.clear_event_system_selection(host, false);
        PROSCENIA_EXPECT(s_selected == PROSCENIA_VM_HANDLE_NULL);
        PROSCENIA_EXPECT(s_set_sel_calls.size() == 3u);
        bridge.clear_event_system_selection(host, false);
        PROSCENIA_EXPECT(s_set_sel_calls.size() == 3u);

        host->vtable->release_handle(host, btn_gc);
        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
    });

    proscenia::test::register_test("script_abi.audio_mixer_volume_and_focus_sync", [] {
        proscenia_script_host_t* host = nullptr;
        char err[256] = {};
        proscenia_error_buf_t eb{err, sizeof(err)};
        PROSCENIA_EXPECT(proscenia_mock_backend_descriptor()->create_host(&host, &eb) ==
                         PROSCENIA_SCRIPT_OK);
        proscenia::Runtime runtime(host);
        proscenia::RuntimeConfig cfg{};
        cfg.forbid_jit = true;
        PROSCENIA_EXPECT(runtime.initialize(cfg).has_value());

        proscenia_vm_assembly_t asm_core = 0, asm_audio = 0;
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr,
                                                           0, &asm_core, &eb) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.AudioModule", nullptr,
                                                           0, &asm_audio, &eb) == PROSCENIA_SCRIPT_OK);
        auto reg_cls = [&](proscenia_vm_assembly_t a, const char* ns, const char* name) {
            proscenia_vm_class_t c = 0;
            PROSCENIA_EXPECT(proscenia_mock_register_class(host, a, ns, name, &c) ==
                             PROSCENIA_SCRIPT_OK);
            return c;
        };
        (void)reg_cls(asm_core, "UnityEngine", "GameObject");
        (void)reg_cls(asm_core, "UnityEngine", "Transform");
        (void)reg_cls(asm_core, "UnityEngine", "Component");
        (void)reg_cls(asm_audio, "UnityEngine.Audio", "AudioMixer");
        (void)reg_cls(asm_audio, "UnityEngine.Audio", "AudioMixerGroup");
        (void)reg_cls(asm_audio, "UnityEngine", "AudioSource");
        (void)reg_cls(asm_audio, "UnityEngine", "AudioListener");
        (void)reg_cls(asm_audio, "UnityEngine", "AudioClip");

        static std::unordered_map<proscenia_vm_object_t, void*> s_cached_ptr;
        static std::unordered_map<proscenia_vm_object_t, std::vector<proscenia_vm_object_t>>
            s_arrays;
        static proscenia_vm_assembly_t s_asm_audio = 0;
        static proscenia_script_status_t (*s_orig_create_arr)(
            proscenia_script_host_t*, proscenia_vm_class_t, const proscenia_vm_object_t*, size_t,
            proscenia_vm_object_t*, proscenia_error_buf_t*) = nullptr;
        s_cached_ptr.clear();
        s_arrays.clear();
        s_asm_audio = asm_audio;
        const auto* orig_vt = host->vtable;
        s_orig_create_arr = orig_vt->create_object_array;
        proscenia_script_host_vtable_t vt = *orig_vt;
        vt.create_object_array = [](proscenia_script_host_t* h, proscenia_vm_class_t elem_cls,
                                    const proscenia_vm_object_t* items, size_t count,
                                    proscenia_vm_object_t* out_arr,
                                    proscenia_error_buf_t* out_err) -> proscenia_script_status_t {
            const auto st = s_orig_create_arr(h, elem_cls, items, count, out_arr, out_err);
            if (st == PROSCENIA_SCRIPT_OK && out_arr && *out_arr != PROSCENIA_VM_HANDLE_NULL) {
                s_arrays[*out_arr] =
                    items ? std::vector<proscenia_vm_object_t>(items, items + count)
                          : std::vector<proscenia_vm_object_t>(count, 0);
            }
            return st;
        };
        vt.load_assembly_bytes = [](proscenia_script_host_t*, const char* name, const uint8_t*,
                                    size_t, proscenia_vm_assembly_t* out_asm,
                                    proscenia_error_buf_t*) -> proscenia_script_status_t {
            if (name && out_asm && std::strcmp(name, "UnityEngine.AudioModule") == 0) {
                *out_asm = s_asm_audio;
                return PROSCENIA_SCRIPT_OK;
            }
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        };
        vt.set_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj, const char* name,
                              void* ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0) {
                s_cached_ptr[obj] = ptr;
                return PROSCENIA_SCRIPT_OK;
            }
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        };
        vt.get_field_ptr = [](proscenia_script_host_t*, proscenia_vm_object_t obj, const char* name,
                              void** out_ptr) -> proscenia_script_status_t {
            if (name && std::strcmp(name, "m_CachedPtr") == 0 && out_ptr) {
                auto it = s_cached_ptr.find(obj);
                *out_ptr = (it != s_cached_ptr.end()) ? it->second : nullptr;
                return PROSCENIA_SCRIPT_OK;
            }
            return PROSCENIA_SCRIPT_ERR_NOT_FOUND;
        };
        host->vtable = &vt;

        auto pu8 = [](std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); };
        auto pu16 = [](std::vector<uint8_t>& b, uint16_t v) {
            b.push_back(static_cast<uint8_t>(v & 0xFFu));
            b.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
        };
        auto pu32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 0; i < 4; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto pi32 = [&](std::vector<uint8_t>& b, int32_t v) { pu32(b, static_cast<uint32_t>(v)); };
        auto pu64 = [](std::vector<uint8_t>& b, uint64_t v) {
            for (int i = 0; i < 8; ++i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto pi64 = [&](std::vector<uint8_t>& b, int64_t v) { pu64(b, static_cast<uint64_t>(v)); };
        auto pbe32 = [](std::vector<uint8_t>& b, uint32_t v) {
            for (int i = 3; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto pbe64 = [](std::vector<uint8_t>& b, uint64_t v) {
            for (int i = 7; i >= 0; --i) b.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
        };
        auto pf32 = [&](std::vector<uint8_t>& b, float v) {
            uint32_t u = 0;
            std::memcpy(&u, &v, 4);
            pu32(b, u);
        };
        auto pzeros = [](std::vector<uint8_t>& b, size_t n) { b.insert(b.end(), n, 0u); };
        auto palign4 = [](std::vector<uint8_t>& b) {
            while ((b.size() % 4u) != 0u) b.push_back(0u);
        };
        auto pstr = [&](std::vector<uint8_t>& b, const std::string& s) {
            pu32(b, static_cast<uint32_t>(s.size()));
            b.insert(b.end(), s.begin(), s.end());
            palign4(b);
        };
        auto pcstr = [](std::vector<uint8_t>& b, const std::string& s) {
            b.insert(b.end(), s.begin(), s.end());
            b.push_back(0u);
        };
        auto ppptr = [&](std::vector<uint8_t>& b, int32_t fid, int64_t pid) {
            pi32(b, fid);
            pi64(b, pid);
        };
        auto crc32 = [](const std::string& s) -> uint32_t {
            uint32_t c = 0xFFFFFFFFu;
            for (char ch : s) {
                c ^= static_cast<uint32_t>(static_cast<unsigned char>(ch));
                for (int k = 0; k < 8; ++k) c = (c >> 1u) ^ (0xEDB88320u & (0u - (c & 1u)));
            }
            return ~c;
        };

        struct ObjDef {
            int64_t pid;
            int32_t cid;
            std::vector<uint8_t> payload;
        };
        std::vector<ObjDef> objs;
        const uint8_t guid_master[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
        const uint8_t guid_bgm[16] = {21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36};
        const uint8_t guid_sfx[16] = {41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56};

        // GameObject #1 with Transform #2 and AudioSource #3 (routed to BGM group #12, volume=0.8)
        {
            std::vector<uint8_t> p;
            pu32(p, 2u);
            ppptr(p, 0, 2);
            ppptr(p, 0, 3);
            pu32(p, 0u);
            pstr(p, "BgmPlayer");
            pu16(p, 0u);
            pu8(p, 1u);
            objs.push_back({1, 1, std::move(p)});
        }
        {
            std::vector<uint8_t> p;
            ppptr(p, 0, 1);
            pf32(p, 0.f); pf32(p, 0.f); pf32(p, 0.f); pf32(p, 1.f);
            pf32(p, 0.f); pf32(p, 0.f); pf32(p, 0.f);
            pf32(p, 1.f); pf32(p, 1.f); pf32(p, 1.f);
            pu32(p, 0u);
            ppptr(p, 0, 0);
            objs.push_back({2, 4, std::move(p)});
        }
        {
            // AudioSource #3: outputAudioMixerGroup = #12 (BGM), clip = #0, PlayOnAwake=0, vol=0.8, pitch=1.0, loop=1, mute=0
            std::vector<uint8_t> p;
            ppptr(p, 0, 1);
            pu8(p, 1u); pzeros(p, 3u);
            ppptr(p, 0, 12);
            ppptr(p, 0, 0);
            pu8(p, 0u); pzeros(p, 3u);
            pf32(p, 0.8f);
            pf32(p, 1.0f);
            pu8(p, 1u);
            pu8(p, 0u);
            pzeros(p, 2u);
            objs.push_back({3, 82, std::move(p)});
        }
        // AudioMixer #10 ("TestMixer") with Master (#11), BGM (#12), SFX (#13)
        {
            std::vector<uint8_t> p;
            pstr(p, "TestMixer");
            ppptr(p, 0, 0);  // m_OutputGroup
            ppptr(p, 0, 11); // m_MasterGroup
            pu32(p, 1u); ppptr(p, 0, 14); // m_Snapshots
            ppptr(p, 0, 14); // m_StartSnapshot
            pf32(p, -80.0f); // m_SuspendThreshold
            pu8(p, 1u); pzeros(p, 3u); // m_EnableSuspend
            pi32(p, 0); // m_UpdateMode
            // groups: Master (parent=-1, vol=0, pitch=1), BGM (parent=0, vol=2, pitch=3), SFX (parent=0, vol=4, pitch=5)
            pu32(p, 3u);
            pi32(p, -1); pu32(p, 0u); pu32(p, 1u); pzeros(p, 4u);
            pi32(p, 0);  pu32(p, 2u); pu32(p, 3u); pzeros(p, 4u);
            pi32(p, 0);  pu32(p, 4u); pu32(p, 5u); pzeros(p, 4u);
            // groupGUIDs
            pu32(p, 3u);
            p.insert(p.end(), guid_master, guid_master + 16);
            p.insert(p.end(), guid_bgm, guid_bgm + 16);
            p.insert(p.end(), guid_sfx, guid_sfx + 16);
            // effects, effectGUIDs, numSideChainBuffers
            pu32(p, 0u); pu32(p, 0u); pu32(p, 0u);
            // snapshots (1)
            pu32(p, 1u);
            pu32(p, 0x12345678u);
            pu32(p, 6u);
            pf32(p, 0.f); pf32(p, 1.f); pf32(p, 0.f); pf32(p, 1.f); pf32(p, 0.f); pf32(p, 1.f);
            pu32(p, 0u); pu32(p, 0u);
            // snapshotGUIDs
            pu32(p, 1u); pzeros(p, 16u);
            // groupNameBuffer, snapshotNameBuffer, pluginEffectNameBuffer
            const std::string gnb = std::string("Master\0BGM\0SFX\0", 15);
            pu32(p, static_cast<uint32_t>(gnb.size()));
            p.insert(p.end(), gnb.begin(), gnb.end());
            palign4(p);
            const std::string snb = std::string("Snapshot\0", 9);
            pu32(p, static_cast<uint32_t>(snb.size()));
            p.insert(p.end(), snb.begin(), snb.end());
            palign4(p);
            pu32(p, 1u); pu8(p, 0u); palign4(p);
            // exposedParameterNames / Indices
            pu32(p, 3u);
            pu32(p, crc32("Master Volume"));
            pu32(p, crc32("BGM Volume"));
            pu32(p, crc32("SFX Volume"));
            pu32(p, 3u);
            pu32(p, 0u);
            pu32(p, 2u);
            pu32(p, 4u);
            objs.push_back({10, 241, std::move(p)});
        }
        // Master group #11
        {
            std::vector<uint8_t> p;
            pstr(p, "Master");
            ppptr(p, 0, 10);
            p.insert(p.end(), guid_master, guid_master + 16);
            pu32(p, 2u); ppptr(p, 0, 12); ppptr(p, 0, 13);
            objs.push_back({11, 243, std::move(p)});
        }
        // BGM group #12
        {
            std::vector<uint8_t> p;
            pstr(p, "BGM");
            ppptr(p, 0, 10);
            p.insert(p.end(), guid_bgm, guid_bgm + 16);
            pu32(p, 0u);
            objs.push_back({12, 243, std::move(p)});
        }
        // SFX group #13
        {
            std::vector<uint8_t> p;
            pstr(p, "SFX");
            ppptr(p, 0, 10);
            p.insert(p.end(), guid_sfx, guid_sfx + 16);
            pu32(p, 0u);
            objs.push_back({13, 243, std::move(p)});
        }

        std::unordered_map<int32_t, int32_t> cid_to_tidx;
        std::vector<int32_t> type_cids;
        for (const auto& o : objs) {
            if (cid_to_tidx.find(o.cid) == cid_to_tidx.end()) {
                cid_to_tidx[o.cid] = static_cast<int32_t>(type_cids.size());
                type_cids.push_back(o.cid);
            }
        }
        std::vector<uint8_t> data_blob;
        std::vector<uint64_t> offsets;
        for (const auto& o : objs) {
            while ((data_blob.size() % 8u) != 0u) data_blob.push_back(0u);
            offsets.push_back(data_blob.size());
            data_blob.insert(data_blob.end(), o.payload.begin(), o.payload.end());
        }
        std::vector<uint8_t> meta;
        pcstr(meta, "6000.0.48f1");
        pi32(meta, 19); pu8(meta, 0);
        pu32(meta, static_cast<uint32_t>(type_cids.size()));
        for (int32_t cid : type_cids) {
            pi32(meta, cid); pu8(meta, 0); pu16(meta, 0xFFFFu);
            pzeros(meta, 16u);
        }
        pu32(meta, static_cast<uint32_t>(objs.size()));
        while ((meta.size() % 4u) != 0u) pu8(meta, 0);
        for (size_t i = 0; i < objs.size(); ++i) {
            pi64(meta, objs[i].pid); pu64(meta, offsets[i]);
            pu32(meta, static_cast<uint32_t>(objs[i].payload.size()));
            pi32(meta, cid_to_tidx[objs[i].cid]);
        }
        pu32(meta, 0u); pu32(meta, 0u);
        const uint64_t data_off = 48u + meta.size();
        const uint64_t total_sz = data_off + data_blob.size();
        std::vector<uint8_t> sf_bytes;
        pbe32(sf_bytes, 0u); pbe32(sf_bytes, 0u); pbe32(sf_bytes, 22u); pbe32(sf_bytes, 0u);
        pu8(sf_bytes, 0u); pzeros(sf_bytes, 3u);
        pbe32(sf_bytes, static_cast<uint32_t>(meta.size()));
        pbe64(sf_bytes, total_sz); pbe64(sf_bytes, data_off); pbe64(sf_bytes, 0u);
        sf_bytes.insert(sf_bytes.end(), meta.begin(), meta.end());
        sf_bytes.insert(sf_bytes.end(), data_blob.begin(), data_blob.end());

        const auto tmp_dir = std::filesystem::temp_directory_path() / "proscenia_test_audio_mixer";
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
        std::filesystem::create_directories(tmp_dir, ec);
        {
            std::ofstream ofs(tmp_dir / "level0", std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(sf_bytes.data()),
                      static_cast<std::streamsize>(sf_bytes.size()));
        }

        proscenia::AssetDatabase assets(tmp_dir.string());
        proscenia::UnityObjectBridge bridge;
        float last_notified_gain = -1.0f;
        int volume_cb_calls = 0;
        bridge.set_audio_volume_callback([&](const proscenia::NativeAssetObject&, float gain) {
            last_notified_gain = gain;
            ++volume_cb_calls;
        });
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, asm_core).has_value());
        PROSCENIA_EXPECT(bridge.materialize_scene(host, "level0") >= 1u);

        const auto* go = bridge.find_go_by_name("BgmPlayer");
        PROSCENIA_EXPECT(go != nullptr);
        proscenia::NativeAssetObject* src_nat = nullptr;
        for (auto* c : go->components) {
            if (c && c->class_id == 82) src_nat = c;
        }
        PROSCENIA_EXPECT(src_nat != nullptr);
        PROSCENIA_EXPECT(std::fabs(src_nat->audio_volume - 0.8f) < 1e-4f);
        PROSCENIA_EXPECT(src_nat->audio_output_mixer_group != nullptr);
        PROSCENIA_EXPECT(src_nat->audio_output_mixer_group->name_utf8 == "BGM");
        auto* mixer_nat = src_nat->audio_output_mixer_group->audio_mixer_owner;
        PROSCENIA_EXPECT(mixer_nat != nullptr);

        // Verify AudioMixerGroup::get_audioMixer and AudioSource::get_outputAudioMixerGroup.
        proscenia_value_t one_ptr{};
        proscenia_value_t res{};
        one_ptr.kind = PROSCENIA_VAL_PTR;
        one_ptr.as.ptr = src_nat->audio_output_mixer_group;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Audio.AudioMixerGroup::get_audioMixer", 1u,
                             &one_ptr, &res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.as.obj != PROSCENIA_VM_HANDLE_NULL);

        one_ptr.as.ptr = src_nat;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioSource::get_outputAudioMixerGroup", 1u,
                             &one_ptr, &res, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.as.obj != PROSCENIA_VM_HANDLE_NULL);

        // Verify FindMatchingGroups_Injected with UTF-16 span.
        struct TestSpan { const void* begin; int32_t length; };
        const std::u16string bgm_u16 = u"BGM";
        TestSpan bgm_span{bgm_u16.data(), static_cast<int32_t>(bgm_u16.size())};
        proscenia_value_t fg_args[2]{};
        fg_args[0].kind = PROSCENIA_VAL_PTR;
        fg_args[0].as.ptr = mixer_nat;
        fg_args[1].kind = PROSCENIA_VAL_PTR;
        fg_args[1].as.ptr = &bgm_span;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Audio.AudioMixer::FindMatchingGroups_Injected", 2u,
                             fg_args, &res, nullptr) == PROSCENIA_SCRIPT_OK);
        auto ait = s_arrays.find(res.as.obj);
        PROSCENIA_EXPECT(ait != s_arrays.end());
        PROSCENIA_EXPECT(ait->second.size() == 1u);

        // Set Master Volume = -6 dB and BGM Volume = -6 dB -> combined -12 dB (~0.2512) * 0.8 = ~0.201.
        auto set_mixer_db = [&](const char* param, float db) -> bool {
            proscenia_value_t args[3]{};
            args[0].kind = PROSCENIA_VAL_PTR;
            args[0].as.ptr = mixer_nat;
            args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            args[1].as.utf8 = {param, std::strlen(param)};
            args[2].kind = PROSCENIA_VAL_F32;
            args[2].as.f32 = db;
            proscenia_value_t r{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Audio.AudioMixer::SetFloat", 3u, args, &r,
                                 nullptr) == PROSCENIA_SCRIPT_OK);
            return r.as.b != 0;
        };
        auto get_mixer_db = [&](const char* param, float& out_db) -> bool {
            proscenia_value_t args[3]{};
            args[0].kind = PROSCENIA_VAL_PTR;
            args[0].as.ptr = mixer_nat;
            args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
            args[1].as.utf8 = {param, std::strlen(param)};
            args[2].kind = PROSCENIA_VAL_PTR;
            args[2].as.ptr = &out_db;
            proscenia_value_t r{};
            PROSCENIA_EXPECT(host->vtable->invoke_icall(
                                 host, "UnityEngine.Audio.AudioMixer::GetFloat", 3u, args, &r,
                                 nullptr) == PROSCENIA_SCRIPT_OK);
            return r.as.b != 0;
        };

        PROSCENIA_EXPECT(set_mixer_db("Master Volume", -6.0f));
        PROSCENIA_EXPECT(volume_cb_calls >= 1);
        const float expected_6db = 0.8f * std::pow(10.0f, -6.0f / 20.0f);
        PROSCENIA_EXPECT(std::fabs(last_notified_gain - expected_6db) < 1e-3f);

        PROSCENIA_EXPECT(set_mixer_db("BGM Volume", -6.0f));
        const float expected_12db = 0.8f * std::pow(10.0f, -12.0f / 20.0f);
        PROSCENIA_EXPECT(std::fabs(last_notified_gain - expected_12db) < 1e-3f);

        float read_db = 0.0f;
        PROSCENIA_EXPECT(get_mixer_db("BGM Volume", read_db));
        PROSCENIA_EXPECT(std::fabs(read_db - (-6.0f)) < 1e-4f);
        PROSCENIA_EXPECT(!get_mixer_db("UnknownParam", read_db));

        // -80 dB fully mutes.
        PROSCENIA_EXPECT(set_mixer_db("BGM Volume", -80.0f));
        PROSCENIA_EXPECT(std::fabs(last_notified_gain) < 1e-5f);

        // ClearFloat restores BGM to default 0 dB (only Master -6 dB remains).
        proscenia_value_t cf_args[2]{};
        cf_args[0].kind = PROSCENIA_VAL_PTR;
        cf_args[0].as.ptr = mixer_nat;
        cf_args[1].kind = PROSCENIA_VAL_UTF8_VIEW;
        cf_args[1].as.utf8 = {"BGM Volume", 10};
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Audio.AudioMixer::ClearFloat", 2u, cf_args, &res,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.as.b != 0);
        PROSCENIA_EXPECT(std::fabs(last_notified_gain - expected_6db) < 1e-3f);

        // AudioListener.volume and AudioListener.pause cascade to active sources.
        proscenia_value_t lv{};
        lv.kind = PROSCENIA_VAL_F32;
        lv.as.f32 = 0.5f;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioListener::set_volume", 1u, &lv, nullptr,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(last_notified_gain - expected_6db * 0.5f) < 1e-3f);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioListener::get_volume", 0u, nullptr, &res,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(res.as.f32 - 0.5f) < 1e-4f);

        proscenia_value_t lp{};
        lp.kind = PROSCENIA_VAL_BOOL;
        lp.as.b = 1;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioListener::set_pause", 1u, &lp, nullptr,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(last_notified_gain) < 1e-5f);
        lp.as.b = 0;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.AudioListener::set_pause", 1u, &lp, nullptr,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(std::fabs(last_notified_gain - expected_6db * 0.5f) < 1e-3f);

        // Application.isFocused reflects set_app_focused.
        bridge.set_app_focused(false);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Application::get_isFocused", 0u, nullptr, &res,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.as.b == 0);
        bridge.set_app_focused(true);
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                             host, "UnityEngine.Application::get_isFocused", 0u, nullptr, &res,
                             nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(res.as.b == 1);

        bridge.release_all(host);
        runtime.shutdown();
        host->vtable = orig_vt;
        host->vtable->destroy(host);
        std::filesystem::remove_all(tmp_dir, ec);
    });
}
