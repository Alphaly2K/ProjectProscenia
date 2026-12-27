#include "il2cpp_wire_backend.h"
#include "il2cpp_wire_marshal.hpp"

#include "proscenia/assets/player_probe.hpp"
#include "proscenia/engine/runtime.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace fs = std::filesystem;
using namespace proscenia::il2cpp_wire;

namespace {

int g_failures = 0;

void expect_impl(bool cond, const char* expr, int line) {
    if (!cond) {
        std::fprintf(stderr, "  [ASSERT FAIL] line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define EXPECT(cond) expect_impl((cond), #cond, __LINE__)

void write_bytes(const fs::path& p, const std::vector<uint8_t>& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

std::vector<uint8_t> make_minimal_pe64() {
    std::vector<uint8_t> pe(0x100, 0u);
    pe[0] = 'M';
    pe[1] = 'Z';
    pe[0x3C] = 0x80u;
    pe[0x80] = 'P';
    pe[0x81] = 'E';
    pe[0x84] = 0x64u; // IMAGE_FILE_MACHINE_AMD64 (0x8664)
    pe[0x85] = 0x86u;
    return pe;
}

void test_descriptor_and_c11_abi() {
    const auto* desc = proscenia_il2cpp_wire_backend_descriptor();
    EXPECT(desc != nullptr);
    if (!desc) return;
    EXPECT(desc->struct_size == sizeof(proscenia_script_backend_descriptor_t));
    EXPECT(desc->abi_version == PROSCENIA_SCRIPT_ABI_VERSION);
    EXPECT(desc->backend_name != nullptr && std::strcmp(desc->backend_name, "il2cpp-wire-win64") == 0);
    EXPECT((desc->capabilities & PROSCENIA_SCRIPT_CAP_NO_JIT) != 0u);
    EXPECT((desc->capabilities & PROSCENIA_SCRIPT_CAP_WIN64_IL2CPP) != 0u);
    EXPECT((desc->capabilities & PROSCENIA_SCRIPT_CAP_REFLECTION) != 0u);
    EXPECT((desc->capabilities & PROSCENIA_SCRIPT_CAP_GC_HANDLES) != 0u);
    EXPECT(desc->create_host != nullptr);

    proscenia_script_host_t* host = nullptr;
    char err_buf[256] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    EXPECT(desc->create_host(&host, &err) == PROSCENIA_SCRIPT_OK);
    EXPECT(host != nullptr && host->vtable != nullptr);
    if (!host) return;

    EXPECT(host->vtable->struct_size == sizeof(proscenia_script_host_vtable_t));
    EXPECT(host->vtable->abi_version == PROSCENIA_SCRIPT_ABI_VERSION);
    EXPECT((host->vtable->capabilities & PROSCENIA_SCRIPT_CAP_NO_JIT) != 0u);
    EXPECT(host->vtable->init != nullptr);
    EXPECT(host->vtable->shutdown != nullptr);
    EXPECT(host->vtable->register_icall != nullptr);
    EXPECT(host->vtable->invoke_icall != nullptr);
    EXPECT(host->vtable->load_assembly_bytes != nullptr);
    EXPECT(host->vtable->find_class != nullptr);
    EXPECT(host->vtable->find_method != nullptr);
    EXPECT(host->vtable->create_object != nullptr);
    EXPECT(host->vtable->invoke_method != nullptr);
    EXPECT(host->vtable->set_field_ptr != nullptr);
    EXPECT(host->vtable->get_field_ptr != nullptr);
    EXPECT(host->vtable->get_serializable_fields != nullptr);
    EXPECT(host->vtable->get_array_data != nullptr);
    EXPECT(host->vtable->write_array_data != nullptr);

    // Verify ABI mismatch is rejected cleanly.
    proscenia_script_host_config_t bad_cfg{};
    bad_cfg.struct_size = static_cast<uint32_t>(sizeof(bad_cfg));
    bad_cfg.abi_version = PROSCENIA_SCRIPT_ABI_VERSION + 1u;
    bad_cfg.forbid_jit = 1u;
    EXPECT(host->vtable->init(host, &bad_cfg, &err) == PROSCENIA_SCRIPT_ERR_ABI_MISMATCH);

    // Verify Runtime::initialize accepts forbid_jit = 1 (passes capability gate and fails only
    // because no GameAssembly.dll exists in a nonexistent directory).
    proscenia::Runtime runtime(host);
    proscenia::RuntimeConfig rcfg{};
    rcfg.forbid_jit = true;
    rcfg.game_data_dir = "/nonexistent/proscenia_no_game_data";
    auto init_r = runtime.initialize(rcfg);
    EXPECT(!init_r.has_value());
    EXPECT(init_r.error().code != proscenia::ErrorCode::JitForbidden);
    EXPECT(init_r.error().code != proscenia::ErrorCode::AbiMismatch);

    host->vtable->destroy(host);
    std::printf("[PASS] il2cpp_wire.descriptor_and_c11_abi\n");
}

void test_win64_marshaling() {
    // 1. Register-sized struct rules (Win64 Microsoft x64 ABI: 1, 2, 4, 8 bytes only).
    EXPECT(win64_is_register_sized_struct(1u));
    EXPECT(win64_is_register_sized_struct(2u));
    EXPECT(win64_is_register_sized_struct(4u));
    EXPECT(win64_is_register_sized_struct(8u));
    EXPECT(!win64_is_register_sized_struct(12u)); // Vector3 -> hidden ptr / sret
    EXPECT(!win64_is_register_sized_struct(16u)); // Vector4 -> hidden ptr / sret
    EXPECT(win64_ret_uses_sret(Win64RetKind::Vec3));
    EXPECT(win64_ret_uses_sret(Win64RetKind::Vec4));
    EXPECT(!win64_ret_uses_sret(Win64RetKind::Vec2));
    EXPECT(!win64_ret_uses_sret(Win64RetKind::Gp));
    EXPECT(!win64_ret_uses_sret(Win64RetKind::F32));

    // 2. Positional register + stack argument extraction (slots 0..5).
    wire_dllhost_call_frame_t frame{};
    frame.rcx = 0x1111ULL;
    frame.rdx = 0x2222ULL;
    frame.r8 = 0x3333ULL;
    frame.r9 = 0x4444ULL;
    frame.xmm0 = f32_to_bits(1.5f);
    frame.xmm1 = f64_to_bits(2.75);
    frame.xmm2 = f32_to_bits(-3.25f);
    frame.xmm3 = f64_to_bits(42.125);
    frame.rsp = 0x10000ULL;

    const uint64_t stack_slot4 = 0x5555ULL;
    const uint64_t stack_slot5 = f32_to_bits(9.5f);
    auto mock_read = [&](uint64_t addr, void* out, size_t len) -> bool {
        if (addr == 0x10028ULL && len == 8u) {
            std::memcpy(out, &stack_slot4, 8u);
            return true;
        }
        if (addr == 0x10030ULL && len == 8u) {
            std::memcpy(out, &stack_slot5, 8u);
            return true;
        }
        return false;
    };

    uint64_t v = 0u;
    EXPECT(win64_read_slot(frame, 0u, false, mock_read, v) && v == 0x1111ULL);
    EXPECT(win64_read_slot(frame, 1u, true, mock_read, v) && std::fabs(bits_to_f64(v) - 2.75) < 1e-12);
    EXPECT(win64_read_slot(frame, 2u, false, mock_read, v) && v == 0x3333ULL);
    EXPECT(win64_read_slot(frame, 3u, true, mock_read, v) && std::fabs(bits_to_f64(v) - 42.125) < 1e-12);
    EXPECT(win64_read_slot(frame, 4u, false, mock_read, v) && v == 0x5555ULL);
    EXPECT(win64_read_slot(frame, 5u, true, mock_read, v) && std::fabs(bits_to_f32(v) - 9.5f) < 1e-6f);

    // 3. Return encoding: F32 -> XMM0 + flag, Vec2 -> packed RAX, Vec3 -> sret write + RAX=sret.
    proscenia_value_t r_f32{};
    r_f32.kind = PROSCENIA_VAL_F32;
    r_f32.as.f32 = 3.5f;
    EXPECT(win64_encode_return(Win64RetKind::F32, 0u, r_f32, nullptr, nullptr, nullptr, frame));
    EXPECT((frame.ret_flags & WIRE_DLLHOST_RET_FLAG_XMM0) != 0u);
    EXPECT(std::fabs(bits_to_f32(frame.ret_xmm0) - 3.5f) < 1e-6f);

    proscenia_value_t r_v2{};
    r_v2.kind = PROSCENIA_VAL_VEC2;
    r_v2.as.v2 = {12.5f, -7.25f};
    EXPECT(win64_encode_return(Win64RetKind::Vec2, 0u, r_v2, nullptr, nullptr, nullptr, frame));
    EXPECT(frame.ret_flags == 0u);
    const auto unpacked_v2 = bits_to_vec2(frame.ret_rax);
    EXPECT(std::fabs(unpacked_v2.x - 12.5f) < 1e-6f && std::fabs(unpacked_v2.y - (-7.25f)) < 1e-6f);

    proscenia_value_t r_v3{};
    r_v3.kind = PROSCENIA_VAL_VEC3;
    r_v3.as.v3 = {1.0f, 2.0f, 3.0f};
    proscenia_abi_vec3_t written_v3{};
    uint64_t written_addr = 0u;
    auto mock_write = [&](uint64_t addr, const void* data, size_t len) -> bool {
        written_addr = addr;
        if (len == sizeof(written_v3)) {
            std::memcpy(&written_v3, data, len);
            return true;
        }
        return false;
    };
    EXPECT(win64_encode_return(Win64RetKind::Vec3, 0x20000ULL, r_v3, nullptr, nullptr, mock_write,
                               frame));
    EXPECT(frame.ret_rax == 0x20000ULL);
    EXPECT(written_addr == 0x20000ULL);
    EXPECT(std::fabs(written_v3.x - 1.0f) < 1e-6f && std::fabs(written_v3.y - 2.0f) < 1e-6f &&
           std::fabs(written_v3.z - 3.0f) < 1e-6f);

    // 4. UTF-8 <-> UTF-16 roundtrip (ASCII + CJK + astral surrogate pair).
    const std::string utf8_sample = "Hello \xE4\xB8\x96\xE7\x95\x8C \xF0\x9F\x98\x80";
    const std::u16string u16 = utf8_to_utf16(utf8_sample);
    std::vector<uint16_t> raw_u16(u16.begin(), u16.end());
    const std::string back = utf16_to_utf8(raw_u16.data(), static_cast<int32_t>(raw_u16.size()));
    EXPECT(back == utf8_sample);

    // 5. Guest Windows C:\ path mapping for wire GuestFs (bidirectional).
    const fs::path base = fs::temp_directory_path() / "proscenia_wire_path_test";
    std::error_code ec;
    fs::create_directories(base / "Game_Data" / "il2cpp_data", ec);
    const std::string wp = to_wire_guest_windows_path(base, base / "Game_Data" / "il2cpp_data");
    EXPECT(wp == "C:\\Game_Data\\il2cpp_data");
    const std::string outside = to_wire_guest_windows_path(base, base.parent_path());
    EXPECT(outside.empty());
    const std::string back_host =
        from_wire_guest_windows_path(base, "C:/Game_Data/StreamingAssets\\aa\\bundle.ab");
    EXPECT(back_host == (base / "Game_Data" / "StreamingAssets" / "aa" / "bundle.ab").string());
    const std::string back_url =
        from_wire_guest_windows_path(base, "file:///C:/Game_Data/test.bin");
    EXPECT(back_url == std::string("file://") + (base / "Game_Data" / "test.bin").string());
    EXPECT(from_wire_guest_windows_path(base, "/already/posix/path").empty());
    fs::remove_all(base, ec);

    // 6. ManagedSpanWrapper and BlittableArrayWrapper element stride / in-place writeback rules.
    bool in_place = false;
    EXPECT(win64_span_elem_size("UnityEngine.Object::GetName_Injected", 1u, &in_place) == 2u &&
           !in_place);
    EXPECT(win64_span_elem_size(
               "UnityEngine.TextCore.LowLevel.FontEngine::TryAddGlyphsToTexture_Internal_Injected",
               0u, &in_place) == 4u &&
           !in_place);
    EXPECT(win64_span_elem_size(
               "UnityEngine.TextCore.LowLevel.FontEngine::TryAddGlyphsToTexture_Internal_Injected",
               9u, &in_place) == 48u &&
           in_place);
    EXPECT(win64_span_elem_size("UnityEngine.ImageConversion::LoadImage_Injected", 1u, &in_place) ==
               1u &&
           !in_place);
    EXPECT(win64_span_elem_size("UnityEngine.Mesh::SetVertexBufferParamsFromArray_Injected", 2u,
                                &in_place) == 16u &&
           !in_place);
    EXPECT(win64_span_elem_size("UnityEngine.AnimationCurve::SetKeysWithSpan_Injected", 1u,
                                &in_place) == 32u &&
           !in_place);

    EXPECT(win64_blit_array_elem_size("UnityEngine.TextAsset::get_bytes_Injected", &in_place) ==
               1u &&
           !in_place);
    EXPECT(win64_blit_array_elem_size("UnityEngine.Screen::get_resolutions_Injected", &in_place) ==
               16u &&
           !in_place);
    EXPECT(win64_blit_array_elem_size("UnityEngine.AnimationCurve::GetKeys_Injected", &in_place) ==
               32u &&
           !in_place);
    EXPECT(win64_blit_array_elem_size("UnityEngine.AudioSource::GetOutputDataHelper_Injected",
                                      &in_place) == 4u &&
           in_place);

    std::printf("[PASS] il2cpp_wire.win64_marshaling\n");
}

void test_player_probe_win64_game_assembly() {
    const fs::path base = fs::temp_directory_path() / "proscenia_probe_il2cpp_win64";
    std::error_code ec;
    fs::remove_all(base, ec);

    const fs::path game_root = base / "DemoWinIl2Cpp";
    write_bytes(game_root / "UnityPlayer.dll", make_minimal_pe64());
    write_bytes(game_root / "GameAssembly.dll", make_minimal_pe64());
    write_bytes(game_root / "Demo_Data" / "il2cpp_data" / "Metadata" / "global-metadata.dat",
                {0xAF, 0x1B, 0xB1, 0xFA});

    // Probing game root populates game_assembly_path.
    auto r1 = proscenia::probe_player_directory(game_root.string());
    EXPECT(r1.has_value());
    if (r1) {
        EXPECT(r1.value().platform == proscenia::DetectedPlatform::Windows);
        EXPECT(r1.value().pointer_bits == 64u);
        EXPECT(r1.value().scripting_backend == proscenia::DetectedScriptingBackend::Il2Cpp);
        EXPECT(r1.value().has_global_metadata);
        EXPECT(r1.value().game_assembly_path == (game_root / "GameAssembly.dll").string());
    }

    // Probing *_Data directly also locates sibling GameAssembly.dll.
    auto r2 = proscenia::probe_player_directory((game_root / "Demo_Data").string());
    EXPECT(r2.has_value());
    if (r2) {
        EXPECT(r2.value().scripting_backend == proscenia::DetectedScriptingBackend::Il2Cpp);
        EXPECT(r2.value().game_assembly_path == (game_root / "GameAssembly.dll").string());
    }

    fs::remove_all(base, ec);
    std::printf("[PASS] il2cpp_wire.player_probe_win64_game_assembly\n");
}

std::string find_live_wire_lib() {
    std::error_code ec;
    if (const char* env = std::getenv("PROSCENIA_WIRE_DLLHOST_LIB"); env && env[0]) {
        if (fs::is_regular_file(env, ec)) return env;
    }
#if defined(PROSCENIA_TEST_WIRE_DLLHOST_LIB)
    if (fs::is_regular_file(PROSCENIA_TEST_WIRE_DLLHOST_LIB, ec)) {
        return PROSCENIA_TEST_WIRE_DLLHOST_LIB;
    }
#endif
    const fs::path dev_lib =
        "/Users/alphaly/Projects/wire/crates/wire-dllhost/target/release/libwire_dllhost.dylib";
    if (fs::is_regular_file(dev_lib, ec)) return dev_lib.string();
    return {};
}

bool wire_lib_supports_callbacks(const std::string& lib_path) {
#if defined(_WIN32)
    (void)lib_path;
    return false;
#else
    void* dl = ::dlopen(lib_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!dl) return false;
    const bool has_cb = ::dlsym(dl, "wire_dllhost_register_callback") != nullptr;
    ::dlclose(dl);
    return has_cb;
#endif
}

void test_live_manosaba_if_available() {
    std::error_code ec;
    const fs::path game_dir = "/Users/alphaly/Downloads/manosaba";
    const std::string wire_lib = find_live_wire_lib();
    if (wire_lib.empty() || !fs::is_regular_file(game_dir / "GameAssembly.dll", ec)) {
        std::printf("[SKIP] il2cpp_wire.live_manosaba (libwire_dllhost or manosaba unavailable)\n");
        return;
    }
    const bool force_live =
        std::getenv("PROSCENIA_TEST_IL2CPP_WIRE_LIVE") &&
        std::strcmp(std::getenv("PROSCENIA_TEST_IL2CPP_WIRE_LIVE"), "1") == 0;
    if (!force_live && !wire_lib_supports_callbacks(wire_lib)) {
        std::printf("[SKIP] il2cpp_wire.live_manosaba (libwire_dllhost predates callback ABI)\n");
        return;
    }

    auto probe_r = proscenia::probe_player_directory(game_dir.string());
    EXPECT(probe_r.has_value());
    if (!probe_r) return;
    EXPECT(probe_r.value().scripting_backend == proscenia::DetectedScriptingBackend::Il2Cpp);
    EXPECT(probe_r.value().pointer_bits == 64u);
    EXPECT(!probe_r.value().game_assembly_path.empty());

    proscenia_il2cpp_wire_set_library_path(wire_lib.c_str());
    proscenia_script_host_t* host = nullptr;
    char err_buf[1024] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    EXPECT(proscenia_il2cpp_wire_backend_descriptor()->create_host(&host, &err) ==
           PROSCENIA_SCRIPT_OK);
    if (!host) return;

    proscenia_script_host_config_t cfg{};
    cfg.struct_size = static_cast<uint32_t>(sizeof(cfg));
    cfg.abi_version = PROSCENIA_SCRIPT_ABI_VERSION;
    cfg.forbid_jit = 1u;
    cfg.bcl_dir_utf8 = probe_r.value().game_assembly_path.c_str();
    cfg.game_data_utf8 = probe_r.value().data_dir_path.c_str();

    const auto st = host->vtable->init(host, &cfg, &err);
    if (st != PROSCENIA_SCRIPT_OK) {
        std::fprintf(stderr, "  [LIVE INIT ERROR] status=%d msg=%s\n", static_cast<int>(st),
                     err_buf);
    }
    EXPECT(st == PROSCENIA_SCRIPT_OK);
    if (st == PROSCENIA_SCRIPT_OK) {
        proscenia_script_stats_t stats{};
        EXPECT(host->vtable->get_stats(host, &stats) == PROSCENIA_SCRIPT_OK);
        EXPECT(stats.loaded_assemblies > 0u);
        std::printf("  [LIVE] loaded_assemblies=%llu\n",
                    static_cast<unsigned long long>(stats.loaded_assemblies));

        proscenia_vm_assembly_t asm_mscorlib = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->load_assembly_bytes(host, "mscorlib", nullptr, 0u, &asm_mscorlib,
                                                 &err) == PROSCENIA_SCRIPT_OK);
        EXPECT(asm_mscorlib != PROSCENIA_VM_HANDLE_NULL);

        proscenia_vm_class_t cls_obj = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->find_class(host, asm_mscorlib, "System", "Object", &cls_obj) ==
               PROSCENIA_SCRIPT_OK);
        EXPECT(cls_obj != PROSCENIA_VM_HANDLE_NULL);

        proscenia_vm_method_t m_tostr = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->find_method(host, cls_obj, "ToString", 0u, &m_tostr) ==
               PROSCENIA_SCRIPT_OK);
        EXPECT(m_tostr != PROSCENIA_VM_HANDLE_NULL);

        proscenia_vm_assembly_t asm_core = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->load_assembly_bytes(host, "UnityEngine.CoreModule", nullptr, 0u,
                                                 &asm_core, &err) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_class_t cls_go = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->find_class(host, asm_core, "UnityEngine", "GameObject", &cls_go) ==
               PROSCENIA_SCRIPT_OK);

        // Verify string creation, byte[] read/write, GCHandle roundtrip, and m_CachedPtr proxy.
        proscenia_vm_object_t g_str = PROSCENIA_VM_HANDLE_NULL;
        const char* hello = "proscenia-wire";
        EXPECT(host->vtable->create_string(host, {hello, std::strlen(hello)}, &g_str, &err) ==
               PROSCENIA_SCRIPT_OK);
        EXPECT(g_str != PROSCENIA_VM_HANDLE_NULL);

        const uint8_t init_bytes[4] = {10u, 20u, 30u, 40u};
        proscenia_vm_object_t g_arr = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->create_byte_array(host, init_bytes, 4u, &g_arr, &err) ==
               PROSCENIA_SCRIPT_OK);
        EXPECT(g_arr != PROSCENIA_VM_HANDLE_NULL);
        if (g_arr != PROSCENIA_VM_HANDLE_NULL) {
            const uint8_t patch[2] = {99u, 100u};
            EXPECT(host->vtable->write_array_data(host, g_arr, 1u, patch, 2u) ==
                   PROSCENIA_SCRIPT_OK);
            const void* arr_ptr = nullptr;
            size_t arr_len = 0u, arr_esz = 0u;
            EXPECT(host->vtable->get_array_data(host, g_arr, &arr_ptr, &arr_len, &arr_esz) ==
                   PROSCENIA_SCRIPT_OK);
            EXPECT(arr_len == 4u && arr_esz == 1u && arr_ptr != nullptr);
            if (arr_ptr && arr_len == 4u) {
                const auto* b = static_cast<const uint8_t*>(arr_ptr);
                EXPECT(b[0] == 10u && b[1] == 99u && b[2] == 100u && b[3] == 40u);
            }
        }

        // Verify GC handle retain/resolve/release (including strong GCHandle direct cache) +
        // m_CachedPtr host<->guest proxy roundtrip (including cached-offset fast path).
        proscenia_vm_object_t go_obj = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->create_object(host, cls_go, &go_obj, &err) == PROSCENIA_SCRIPT_OK);
        if (go_obj != PROSCENIA_VM_HANDLE_NULL) {
            proscenia_vm_gc_handle_t gh = PROSCENIA_VM_HANDLE_NULL;
            EXPECT(host->vtable->retain_handle(host, go_obj, 0, &gh) == PROSCENIA_SCRIPT_OK);
            EXPECT(gh != PROSCENIA_VM_HANDLE_NULL);
            for (int iter = 0; iter < 4; ++iter) {
                proscenia_vm_object_t resolved_obj = PROSCENIA_VM_HANDLE_NULL;
                EXPECT(host->vtable->resolve_handle(host, gh, &resolved_obj) ==
                       PROSCENIA_SCRIPT_OK);
                EXPECT(resolved_obj == go_obj);
            }
            EXPECT(host->vtable->release_handle(host, gh) == PROSCENIA_SCRIPT_OK);

            struct FakeNativeObj {
                uint64_t magic = 0x554E495441534F42ULL;
                int32_t instance_id = 4242;
                int32_t class_id = 1;
            } fake_native{};
            EXPECT(host->vtable->set_field_ptr(host, go_obj, "m_CachedPtr", &fake_native) ==
                   PROSCENIA_SCRIPT_OK);
            for (int iter = 0; iter < 3; ++iter) {
                void* got_ptr = nullptr;
                EXPECT(host->vtable->get_field_ptr(host, go_obj, "m_CachedPtr", &got_ptr) ==
                       PROSCENIA_SCRIPT_OK);
                EXPECT(got_ptr == &fake_native);
            }
        }

        // Verify direct System.String::get_Length / get_Chars fast path and out-of-range fallback.
        proscenia_vm_class_t cls_str = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_str_len = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_str_chars = PROSCENIA_VM_HANDLE_NULL;
        if (g_str != PROSCENIA_VM_HANDLE_NULL &&
            host->vtable->find_class(host, asm_mscorlib, "System", "String", &cls_str) ==
                PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls_str, "get_Length", 0u, &m_str_len) ==
                PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls_str, "get_Chars", 1u, &m_str_chars) ==
                PROSCENIA_SCRIPT_OK) {
            proscenia_value_t len_res{};
            EXPECT(host->vtable->invoke_method(host, m_str_len, g_str, 0u, nullptr, &len_res,
                                               &err) == PROSCENIA_SCRIPT_OK);
            EXPECT(len_res.kind == PROSCENIA_VAL_I32 &&
                   len_res.as.i32 == static_cast<int32_t>(std::strlen(hello)));

            proscenia_value_t idx_arg{};
            idx_arg.kind = PROSCENIA_VAL_I32;
            idx_arg.as.i32 = 0;
            proscenia_value_t ch_res{};
            EXPECT(host->vtable->invoke_method(host, m_str_chars, g_str, 1u, &idx_arg, &ch_res,
                                               &err) == PROSCENIA_SCRIPT_OK);
            EXPECT(ch_res.kind == PROSCENIA_VAL_I32 && ch_res.as.i32 == static_cast<int32_t>('p'));

            idx_arg.as.i32 = static_cast<int32_t>(std::strlen(hello)) - 1;
            EXPECT(host->vtable->invoke_method(host, m_str_chars, g_str, 1u, &idx_arg, &ch_res,
                                               &err) == PROSCENIA_SCRIPT_OK);
            EXPECT(ch_res.kind == PROSCENIA_VAL_I32 && ch_res.as.i32 == static_cast<int32_t>('e'));

            // Out-of-bounds index must fall back to guest IL2CPP and raise IndexOutOfRangeException.
            idx_arg.as.i32 = 99;
            err_buf[0] = '\0';
            EXPECT(host->vtable->invoke_method(host, m_str_chars, g_str, 1u, &idx_arg, &ch_res,
                                               &err) == PROSCENIA_SCRIPT_ERR_EXCEPTION);
            EXPECT(std::strstr(err_buf, "IndexOutOfRangeException") != nullptr);

            idx_arg.as.i32 = -1;
            err_buf[0] = '\0';
            EXPECT(host->vtable->invoke_method(host, m_str_chars, g_str, 1u, &idx_arg, &ch_res,
                                               &err) == PROSCENIA_SCRIPT_ERR_EXCEPTION);
        }

        // Verify object creation + managed System.Object::ToString() invocation + negative m_CachedPtr cache.
        proscenia_vm_object_t sys_obj = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->create_object(host, cls_obj, &sys_obj, &err) == PROSCENIA_SCRIPT_OK);
        if (sys_obj != PROSCENIA_VM_HANDLE_NULL) {
            void* missing_ptr = nullptr;
            EXPECT(host->vtable->get_field_ptr(host, sys_obj, "m_CachedPtr", &missing_ptr) ==
                   PROSCENIA_SCRIPT_ERR_NOT_FOUND);
            EXPECT(host->vtable->get_field_ptr(host, sys_obj, "m_CachedPtr", &missing_ptr) ==
                   PROSCENIA_SCRIPT_ERR_NOT_FOUND);
            proscenia_value_t tostr_res{};
            err_buf[0] = '\0';
            const auto ts_st =
                host->vtable->invoke_method(host, m_tostr, sys_obj, 0u, nullptr, &tostr_res, &err);
            if (ts_st != PROSCENIA_SCRIPT_OK) {
                std::fprintf(stderr, "  [LIVE ToString ERROR] status=%d msg=%s\n",
                             static_cast<int>(ts_st), err_buf);
            }
            EXPECT(ts_st == PROSCENIA_SCRIPT_OK);
            EXPECT(tostr_res.kind == PROSCENIA_VAL_OBJECT &&
                   tostr_res.as.obj != PROSCENIA_VM_HANDLE_NULL);
        }

        // Verify icall registration trampoline hooks into guest IL2CPP cleanly, including
        // UnityEngine.Object's static constructor dependency and a re-entrant call back into
        // guest IL2CPP from inside the host callback!
        int offset_hit = 0;
        EXPECT(host->vtable->register_icall(
                   host, "UnityEngine.Object::GetOffsetOfInstanceIDInCPlusPlusObject",
                   +[](void* ud, proscenia_script_host_t*, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t*) {
                       ++(*static_cast<int*>(ud));
                       if (out_res) {
                           out_res->kind = PROSCENIA_VAL_I32;
                           out_res->as.i32 = 8;
                       }
                       return PROSCENIA_SCRIPT_OK;
                   },
                   &offset_hit) == PROSCENIA_SCRIPT_OK);

        struct ReentrantCtx {
            int icall_hit = 0;
            bool nested_string_ok = false;
            bool nested_invoke_ok = false;
            proscenia_vm_method_t m_tostr = PROSCENIA_VM_HANDLE_NULL;
            proscenia_vm_object_t sys_obj = PROSCENIA_VM_HANDLE_NULL;
        } rctx{};
        rctx.m_tostr = m_tostr;
        rctx.sys_obj = sys_obj;

        EXPECT(host->vtable->register_icall(
                   host, "UnityEngine.Object::CurrentThreadIsMainThread",
                   +[](void* ud, proscenia_script_host_t* h, uint32_t, const proscenia_value_t*,
                       proscenia_value_t* out_res, proscenia_error_buf_t* cb_err) {
                       auto* ctx = static_cast<ReentrantCtx*>(ud);
                       ++ctx->icall_hit;
                       // Re-entrant guest allocations & managed method invocation inside callback!
                       proscenia_vm_object_t nested_s = PROSCENIA_VM_HANDLE_NULL;
                       const char* msg = "reentrant-ok";
                       if (h->vtable->create_string(h, {msg, std::strlen(msg)}, &nested_s,
                                                    cb_err) == PROSCENIA_SCRIPT_OK &&
                           nested_s != PROSCENIA_VM_HANDLE_NULL) {
                           ctx->nested_string_ok = true;
                       }
                       if (ctx->m_tostr != PROSCENIA_VM_HANDLE_NULL &&
                           ctx->sys_obj != PROSCENIA_VM_HANDLE_NULL) {
                           proscenia_value_t nested_r{};
                           if (h->vtable->invoke_method(h, ctx->m_tostr, ctx->sys_obj, 0u, nullptr,
                                                        &nested_r, cb_err) == PROSCENIA_SCRIPT_OK &&
                               nested_r.kind == PROSCENIA_VAL_OBJECT &&
                               nested_r.as.obj != PROSCENIA_VM_HANDLE_NULL) {
                               ctx->nested_invoke_ok = true;
                           }
                       }
                       if (out_res) {
                           out_res->kind = PROSCENIA_VAL_BOOL;
                           out_res->as.b = 1;
                       }
                       return PROSCENIA_SCRIPT_OK;
                   },
                   &rctx) == PROSCENIA_SCRIPT_OK);

        proscenia_vm_class_t cls_uobj = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_main = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_class(host, asm_core, "UnityEngine", "Object", &cls_uobj) ==
                PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls_uobj, "CurrentThreadIsMainThread", 0u, &m_main) ==
                PROSCENIA_SCRIPT_OK) {
            proscenia_value_t res{};
            err_buf[0] = '\0';
            const auto inv_st = host->vtable->invoke_method(host, m_main, PROSCENIA_VM_HANDLE_NULL,
                                                            0u, nullptr, &res, &err);
            if (inv_st != PROSCENIA_SCRIPT_OK) {
                std::fprintf(stderr, "  [LIVE ICALL INVOKE ERROR] status=%d msg=%s\n",
                             static_cast<int>(inv_st), err_buf);
            }
            EXPECT(inv_st == PROSCENIA_SCRIPT_OK);
            EXPECT(rctx.icall_hit == 1);
            EXPECT(rctx.nested_string_ok);
            EXPECT(rctx.nested_invoke_ok);
            EXPECT(res.kind == PROSCENIA_VAL_BOOL && res.as.b == 1);
            std::printf("  [LIVE] guest->host->guest re-entrant icall ok "
                        "(icall_hit=%d offset_hit=%d nested_str=%d nested_invoke=%d res=%d)\n",
                        rctx.icall_hit, offset_hit, rctx.nested_string_ok ? 1 : 0,
                        rctx.nested_invoke_ok ? 1 : 0, res.as.b);
        }

        // Verify metadata caching & direct header reads across repeated lookups.
        proscenia_vm_class_t cls_obj_cached = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->find_class(host, asm_mscorlib, "System", "Object", &cls_obj_cached) ==
               PROSCENIA_SCRIPT_OK);
        EXPECT(cls_obj_cached == cls_obj);
        proscenia_vm_class_t cls_from_obj = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->get_object_class(host, sys_obj, &cls_from_obj) ==
               PROSCENIA_SCRIPT_OK);
        EXPECT(cls_from_obj == cls_obj);
        proscenia_vm_method_t m_missing = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->find_method(host, cls_obj, "__DefinitelyMissingMethod__", 0u,
                                         &m_missing) == PROSCENIA_SCRIPT_ERR_NOT_FOUND);
        EXPECT(host->vtable->find_method(host, cls_obj, "__DefinitelyMissingMethod__", 0u,
                                         &m_missing) == PROSCENIA_SCRIPT_ERR_NOT_FOUND);

        // Verify Exception.ToString() formatting reports full managed exception type + message.
        proscenia_vm_class_t cls_int32 = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_parse = PROSCENIA_VM_HANDLE_NULL;
        if (host->vtable->find_class(host, asm_mscorlib, "System", "Int32", &cls_int32) ==
                PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls_int32, "Parse", 1u, &m_parse) ==
                PROSCENIA_SCRIPT_OK) {
            proscenia_value_t arg{};
            const char* bad_num = "not_a_number";
            arg.kind = PROSCENIA_VAL_UTF8_VIEW;
            arg.as.utf8 = {bad_num, std::strlen(bad_num)};
            proscenia_value_t parse_res{};
            err_buf[0] = '\0';
            const auto pst = host->vtable->invoke_method(host, m_parse, PROSCENIA_VM_HANDLE_NULL,
                                                         1u, &arg, &parse_res, &err);
            EXPECT(pst == PROSCENIA_SCRIPT_ERR_EXCEPTION);
            EXPECT(std::strstr(err_buf, "FormatException") != nullptr);
            std::printf("  [LIVE] formatted exception ok: %.120s\n", err_buf);
        }

        // Verify guest-side GC root ring keeps unpinned host-held objects alive across GC.
        std::vector<proscenia_vm_object_t> recent_objs;
        recent_objs.reserve(128u);
        for (int i = 0; i < 128; ++i) {
            proscenia_vm_object_t o = PROSCENIA_VM_HANDLE_NULL;
            EXPECT(host->vtable->create_object(host, cls_obj, &o, &err) == PROSCENIA_SCRIPT_OK);
            recent_objs.push_back(o);
            proscenia_vm_object_t s = PROSCENIA_VM_HANDLE_NULL;
            const std::string txt = "gc-root-ring-probe-" + std::to_string(i);
            EXPECT(host->vtable->create_string(host, {txt.data(), txt.size()}, &s, &err) ==
                   PROSCENIA_SCRIPT_OK);
        }
        EXPECT(host->vtable->collect_garbage(host, 1) == PROSCENIA_SCRIPT_OK);
        for (proscenia_vm_object_t o : recent_objs) {
            proscenia_vm_class_t c = PROSCENIA_VM_HANDLE_NULL;
            EXPECT(host->vtable->get_object_class(host, o, &c) == PROSCENIA_SCRIPT_OK);
            EXPECT(c == cls_obj);
        }
        std::printf("  [LIVE] guest GC root ring survival ok (128 objects + 128 strings)\n");

        // Verify pinned empty-string cache and host-managed strong GCHandle slab pool +
        // lazy real guest GCHandle minting for get_gc_handle_intptr().
        proscenia_vm_object_t empty1 = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_object_t empty2 = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->create_string(host, {"", 0u}, &empty1, &err) == PROSCENIA_SCRIPT_OK);
        EXPECT(host->vtable->create_string(host, {nullptr, 0u}, &empty2, &err) ==
               PROSCENIA_SCRIPT_OK);
        EXPECT(empty1 != PROSCENIA_VM_HANDLE_NULL && empty1 == empty2);

        proscenia_vm_object_t pool_obj = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->create_object(host, cls_obj, &pool_obj, &err) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_gc_handle_t pool_gh = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->retain_handle(host, pool_obj, 0, &pool_gh) == PROSCENIA_SCRIPT_OK);
        EXPECT(pool_gh != PROSCENIA_VM_HANDLE_NULL);
        EXPECT(host->vtable->collect_garbage(host, 1) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_object_t pool_resolved = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->resolve_handle(host, pool_gh, &pool_resolved) == PROSCENIA_SCRIPT_OK);
        EXPECT(pool_resolved == pool_obj);
        void* intptr1 = nullptr;
        void* intptr2 = nullptr;
        EXPECT(host->vtable->get_gc_handle_intptr(host, pool_gh, &intptr1) == PROSCENIA_SCRIPT_OK);
        EXPECT(host->vtable->get_gc_handle_intptr(host, pool_gh, &intptr2) == PROSCENIA_SCRIPT_OK);
        EXPECT(intptr1 != nullptr && intptr1 == intptr2);
        EXPECT((static_cast<uint64_t>(reinterpret_cast<uintptr_t>(intptr1)) &
                0x8000000000000000ULL) == 0u);
        EXPECT(host->vtable->release_handle(host, pool_gh) == PROSCENIA_SCRIPT_OK);
        proscenia_vm_object_t pool_after = PROSCENIA_VM_HANDLE_NULL;
        EXPECT(host->vtable->resolve_handle(host, pool_gh, &pool_after) == PROSCENIA_SCRIPT_OK);
        EXPECT(pool_after == PROSCENIA_VM_HANDLE_NULL);
        std::printf("  [LIVE] empty-string cache + host strong GCHandle slab pool ok\n");

        EXPECT(host->vtable->shutdown(host) == PROSCENIA_SCRIPT_OK);
    }
    host->vtable->destroy(host);
    proscenia_il2cpp_wire_set_library_path(nullptr);
    std::printf("[PASS] il2cpp_wire.live_manosaba\n");
}

} // namespace

int main() {
    test_descriptor_and_c11_abi();
    test_win64_marshaling();
    test_player_probe_win64_game_assembly();
    test_live_manosaba_if_available();

    if (g_failures != 0) {
        std::fprintf(stderr, "test_il2cpp_wire failed (%d assertion failures)\n", g_failures);
        return 1;
    }
    std::printf("Summary: all il2cpp_wire tests passed\n");
    return 0;
}
