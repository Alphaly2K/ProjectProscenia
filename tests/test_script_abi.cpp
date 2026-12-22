#include "test_harness.hpp"

#include "mock_script_backend.h"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"

#include <cstring>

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

        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, PROSCENIA_VM_HANDLE_NULL).has_value());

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
        proscenia_value_t span_arg{};
        span_arg.kind = PROSCENIA_VAL_PTR;
        span_arg.as.ptr = &span;
        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Application::get_persistentDataPath_Injected", 1,
                          &span_arg, nullptr, nullptr) == PROSCENIA_SCRIPT_OK);
        PROSCENIA_EXPECT(span.begin != nullptr && span.length > 0);

        PROSCENIA_EXPECT(host->vtable->invoke_icall(
                          host, "UnityEngine.Bindings.BindingsAllocator::Free", 1, &span_arg,
                          nullptr, nullptr) == PROSCENIA_SCRIPT_OK);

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
        proscenia::AssetDatabase assets(".");
        proscenia::UnityObjectBridge bridge;
        PROSCENIA_EXPECT(bridge.register_icalls(host, &assets, PROSCENIA_VM_HANDLE_NULL).has_value());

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
}
