#include <SDL3/SDL.h>

#include "leanclr_backend.h"
#if defined(PROSCENIA_HAS_IL2CPP)
#include "il2cpp_backend.h"
#endif
#if defined(PROSCENIA_HAS_IL2CPP_WIRE)
#include "il2cpp_wire_backend.h"
#endif
#if defined(PROSCENIA_HAS_MONO)
#include "mono_backend.h"
#endif
#include "steamworks_dylib_provider.hpp"
#include "proscenia/assets/asset_database.hpp"
#include "proscenia/assets/binary_reader.hpp"
#include "proscenia/assets/boot_manifests.hpp"
#include "proscenia/assets/fsb5.hpp"
#include "proscenia/assets/fsb5_vorbis_ogg.hpp"
#include "proscenia/assets/object_decoders.hpp"
#include "proscenia/assets/player_probe.hpp"
#include "proscenia/audio/sdl_audio_backend.hpp"
#include "proscenia/core/memory.hpp"
#include "proscenia/engine/image_codec.hpp"
#include "proscenia/engine/player_frame_renderer.hpp"
#include "proscenia/engine/runtime.hpp"
#include "proscenia/engine/ui_scene_utils.hpp"
#include "proscenia/engine/unity_object_bridge.hpp"

#if defined(PROSCENIA_HAS_SDL_GPU)
#include "proscenia/render/sdl_gpu_render_backend.hpp"
#endif

#if defined(PROSCENIA_HAS_FREETYPE)
#include "proscenia/engine/freetype_text_rasterizer.hpp"
#endif

#if defined(PROSCENIA_HAS_OPUS)
#include "ogg_opus_decoder.hpp"
#endif

#if defined(PROSCENIA_HAS_STB_VORBIS)
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace {

using proscenia::compute_slider_norm;
using proscenia::resolve_ui_click_target;
using proscenia::UiHitEntry;

struct AppInfo {
    std::string company;
    std::string product;
};

int parse_int_flag(std::string_view arg, std::string_view prefix, int fallback) {
    if (!arg.starts_with(prefix)) return fallback;
    const std::string val(arg.substr(prefix.size()));
    return std::max(0, std::atoi(val.c_str()));
}

std::string parse_str_flag(std::string_view arg, std::string_view prefix) {
    if (!arg.starts_with(prefix)) return {};
    return std::string(arg.substr(prefix.size()));
}

AppInfo read_app_info(const std::string& data_dir, const std::string& fallback_name) {
    AppInfo info{};
    info.product = fallback_name;
    std::ifstream in(fs::path(data_dir) / "app.info");
    if (!in.is_open()) return info;
    std::string line1, line2;
    if (std::getline(in, line1)) {
        while (!line1.empty() && (line1.back() == '\r' || line1.back() == '\n')) line1.pop_back();
        info.company = std::move(line1);
    }
    if (std::getline(in, line2)) {
        while (!line2.empty() && (line2.back() == '\r' || line2.back() == '\n')) line2.pop_back();
        if (!line2.empty()) info.product = std::move(line2);
    }
    return info;
}

// Maps SDL3 virtual keycodes into public UnityEngine.KeyCode integer values.
int map_sdl_key_to_unity_keycode(SDL_Keycode key) noexcept {
    switch (key) {
        case SDLK_SPACE: return 32;
        case SDLK_RETURN: return 13;
        case SDLK_KP_ENTER: return 271;
        case SDLK_ESCAPE: return 27;
        case SDLK_TAB: return 9;
        case SDLK_BACKSPACE: return 8;
        case SDLK_DELETE: return 127;
        case SDLK_LEFT: return 276;
        case SDLK_RIGHT: return 275;
        case SDLK_DOWN: return 274;
        case SDLK_UP: return 273;
        case SDLK_INSERT: return 277;
        case SDLK_HOME: return 278;
        case SDLK_END: return 279;
        case SDLK_PAGEUP: return 280;
        case SDLK_PAGEDOWN: return 281;
        case SDLK_F1: return 282;
        case SDLK_F2: return 283;
        case SDLK_F3: return 284;
        case SDLK_F4: return 285;
        case SDLK_F5: return 286;
        case SDLK_F6: return 287;
        case SDLK_F7: return 288;
        case SDLK_F8: return 289;
        case SDLK_F9: return 290;
        case SDLK_F10: return 291;
        case SDLK_F11: return 292;
        case SDLK_F12: return 293;
        case SDLK_RSHIFT: return 303;
        case SDLK_LSHIFT: return 304;
        case SDLK_RCTRL: return 305;
        case SDLK_LCTRL: return 306;
        case SDLK_RALT: return 307;
        case SDLK_LALT: return 308;
        case SDLK_RGUI: return 309;
        case SDLK_LGUI: return 310;
        default: break;
    }
    if (key >= 'A' && key <= 'Z') return static_cast<int>(key - 'A' + 'a');
    if (key >= 32 && key < 127) return static_cast<int>(key);
    return 0;
}

#if defined(PROSCENIA_HAS_STB_VORBIS)
std::unordered_map<uint32_t, std::vector<uint8_t>> load_vorbis_headers(const std::string& dir) {
    std::unordered_map<uint32_t, std::vector<uint8_t>> out;
    if (dir.empty()) return out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        if (!ent.is_regular_file() || ent.path().extension() != ".bin") continue;
        const std::string stem = ent.path().stem().string();
        const uint32_t crc = static_cast<uint32_t>(std::strtoul(stem.c_str(), nullptr, 16));
        if (auto hr = proscenia::read_file_bytes(ent.path().string(), 1024u * 1024u); hr) {
            out.emplace(crc, std::move(hr.value()));
        }
    }
    return out;
}
#endif

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "Usage: proscenia_player <unity-game-dir> [<bcl_dir>] "
                     "[--frames=N] [--silent] [--skip-splash] [--min-loading-ms=N] "
                     "[--vorbis-headers=<dir>] [--persistent-dir=<dir>] [--cache-dir=<dir>] "
                     "[--log-path=<file>] [--width=1280] [--height=720] [--fullscreen] "
                     "[--renderer=sdl_gpu] [--backend=auto|leanclr|mono|il2cpp|il2cpp-wire] "
                     "[--jit|--no-jit] [--mono-lib=<dylib>] [--leanclr-aot-lib=<dylib>] "
                     "[--diag-ui] [--diag-go=FRAME:NAME] "
                     "[--invoke-beh=Type:Method] [--wire-lib=<dylib>] [--wire-dllhost=<dylib>] "
                     "[--wire-dll-dir=<dir>] "
                     "[--wire-map=<pinvoke_key>:<dll>:<export>:<sig>] "
                     "[--click-norm=FRAME:NX,NY] [--hold-norm=FRAME:HOLD_FRAMES:NX,NY] "
                     "[--drag-norm=FRAME:HOLD_FRAMES:NX1,NY1:NX2,NY2] "
                     "[--hold-key=FRAME:HOLD_FRAMES:KEY] [--dump-frame=N:<path.png>] "
                     "[--perf-phases] [--ignore-quit]\n");
        return 2;
    }

    const auto proc_t0 = std::chrono::steady_clock::now();
    const std::string game_dir = argv[1];
    std::string bcl_dir;
    int first_opt_idx = 2;
    if (argc >= 3 && argv[2][0] != '-') {
        bcl_dir = argv[2];
        first_opt_idx = 3;
    }
    int max_frames = 0; // 0 = run until window closes
    bool silent = false;
    bool skip_splash = false;
    bool ignore_quit = false;
    bool perf_phases = false;
    bool mem_stats = false;
    bool diag_ui = false;
    std::vector<std::pair<int, std::string>> diag_go_targets;
    std::string invoke_beh_spec;
    int min_loading_ms = 600;
    bool explicit_min_loading = false;
    std::string vorbis_dir;
    std::string persistent_dir_arg;
    std::string cache_dir_arg;
    std::string log_path_arg;
    std::string wire_dylib;
    std::string wire_dll_dir;
    std::string backend_choice = "auto";
    struct WireMapArg {
        std::string key;
        std::string dll;
        std::string exp;
        std::string sig;
    };
    std::vector<WireMapArg> wire_maps;
    uint32_t win_w = 1280u;
    uint32_t win_h = 720u;
    bool start_fullscreen = false;
    std::string renderer_choice = "sdl_gpu";
    std::string leanclr_aot_lib;
    std::string mono_lib;
    bool forbid_jit = !proscenia::target_allows_jit();
    std::vector<std::tuple<int, float, float>> auto_clicks;
    std::vector<std::tuple<int, float, float>> auto_moves;
    std::vector<std::tuple<int, float, float>> auto_taps;
    std::vector<std::tuple<int, int, float, float, float, float>> auto_holds;
    std::vector<std::tuple<int, int, int>> auto_key_holds;
    std::vector<std::pair<int, std::string>> dump_frames;

    for (int i = first_opt_idx; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg.starts_with("--frames=")) {
            max_frames = parse_int_flag(arg, "--frames=", 0);
        } else if (arg == "--silent") {
            silent = true;
        } else if (arg == "--skip-splash") {
            skip_splash = true;
        } else if (arg == "--ignore-quit") {
            ignore_quit = true;
        } else if (arg == "--perf-phases") {
            perf_phases = true;
        } else if (arg == "--mem-stats") {
            mem_stats = true;
        } else if (arg == "--diag-ui") {
            diag_ui = true;
        } else if (arg.starts_with("--diag-go=")) {
            const std::string s = parse_str_flag(arg, "--diag-go=");
            const auto colon = s.find(':');
            if (colon != std::string::npos && colon + 1u < s.size()) {
                diag_go_targets.emplace_back(std::max(0, std::atoi(s.substr(0, colon).c_str())),
                                             s.substr(colon + 1u));
            } else {
                diag_go_targets.emplace_back(25, s);
            }
        } else if (arg.starts_with("--invoke-beh=")) {
            invoke_beh_spec = parse_str_flag(arg, "--invoke-beh=");
        } else if (arg.starts_with("--dump-frame=")) {
            const std::string s = parse_str_flag(arg, "--dump-frame=");
            const auto colon = s.find(':');
            if (colon != std::string::npos && colon + 1u < s.size()) {
                const int df = std::max(0, std::atoi(s.substr(0, colon).c_str()));
                dump_frames.emplace_back(df, s.substr(colon + 1u));
            }
        } else if (arg.starts_with("--click-norm=")) {
            const std::string s = parse_str_flag(arg, "--click-norm=");
            int cf = 0;
            float nx = 0.5f, ny = 0.5f;
            if (std::sscanf(s.c_str(), "%d:%f,%f", &cf, &nx, &ny) == 3) {
                auto_clicks.emplace_back(cf, nx, ny);
            }
        } else if (arg.starts_with("--move-norm=")) {
            const std::string s = parse_str_flag(arg, "--move-norm=");
            int cf = 0;
            float nx = 0.5f, ny = 0.5f;
            if (std::sscanf(s.c_str(), "%d:%f,%f", &cf, &nx, &ny) == 3) {
                auto_moves.emplace_back(cf, nx, ny);
            }
        } else if (arg.starts_with("--tap-norm=")) {
            const std::string s = parse_str_flag(arg, "--tap-norm=");
            int cf = 0;
            float nx = 0.5f, ny = 0.5f;
            if (std::sscanf(s.c_str(), "%d:%f,%f", &cf, &nx, &ny) == 3) {
                auto_taps.emplace_back(cf, nx, ny);
            }
        } else if (arg.starts_with("--hold-norm=")) {
            const std::string s = parse_str_flag(arg, "--hold-norm=");
            int hf = 0, hold_len = 1;
            float nx = 0.5f, ny = 0.5f;
            if (std::sscanf(s.c_str(), "%d:%d:%f,%f", &hf, &hold_len, &nx, &ny) == 4) {
                auto_holds.emplace_back(hf, std::max(1, hold_len), nx, ny, nx, ny);
            }
        } else if (arg.starts_with("--drag-norm=")) {
            const std::string s = parse_str_flag(arg, "--drag-norm=");
            int hf = 0, hold_len = 1;
            float nx1 = 0.5f, ny1 = 0.5f, nx2 = 0.5f, ny2 = 0.5f;
            if (std::sscanf(s.c_str(), "%d:%d:%f,%f:%f,%f", &hf, &hold_len, &nx1, &ny1, &nx2,
                            &ny2) == 6) {
                auto_holds.emplace_back(hf, std::max(1, hold_len), nx1, ny1, nx2, ny2);
            }
        } else if (arg.starts_with("--hold-key=")) {
            const std::string s = parse_str_flag(arg, "--hold-key=");
            int hf = 0, hold_len = 1;
            char kbuf[32] = {};
            if (std::sscanf(s.c_str(), "%d:%d:%31s", &hf, &hold_len, kbuf) == 3) {
                int kc = 0;
                if (kbuf[0] != '\0' && kbuf[1] == '\0') {
                    kc = static_cast<int>(std::tolower(static_cast<unsigned char>(kbuf[0])));
                } else {
                    kc = std::atoi(kbuf);
                }
                if (kc > 0) {
                    auto_key_holds.emplace_back(hf, hf + std::max(1, hold_len), kc);
                }
            }
        } else if (arg.starts_with("--min-loading-ms=")) {
            min_loading_ms = parse_int_flag(arg, "--min-loading-ms=", 600);
            explicit_min_loading = true;
        } else if (arg.starts_with("--vorbis-headers=")) {
            vorbis_dir = parse_str_flag(arg, "--vorbis-headers=");
        } else if (arg.starts_with("--persistent-dir=")) {
            persistent_dir_arg = parse_str_flag(arg, "--persistent-dir=");
        } else if (arg.starts_with("--cache-dir=")) {
            cache_dir_arg = parse_str_flag(arg, "--cache-dir=");
        } else if (arg.starts_with("--log-path=")) {
            log_path_arg = parse_str_flag(arg, "--log-path=");
        } else if (arg.starts_with("--wire-lib=")) {
            wire_dylib = parse_str_flag(arg, "--wire-lib=");
        } else if (arg.starts_with("--wire-dllhost=")) {
            wire_dylib = parse_str_flag(arg, "--wire-dllhost=");
        } else if (arg.starts_with("--backend=")) {
            backend_choice = parse_str_flag(arg, "--backend=");
        } else if (arg.starts_with("--wire-dll-dir=")) {
            wire_dll_dir = parse_str_flag(arg, "--wire-dll-dir=");
        } else if (arg.starts_with("--wire-map=")) {
            const std::string spec = parse_str_flag(arg, "--wire-map=");
            const auto c3 = spec.rfind(':');
            const auto c2 = (c3 != std::string::npos && c3 > 0u) ? spec.rfind(':', c3 - 1u)
                                                                 : std::string::npos;
            const auto c1 = (c2 != std::string::npos && c2 > 0u) ? spec.rfind(':', c2 - 1u)
                                                                 : std::string::npos;
            if (c1 != std::string::npos && c2 != std::string::npos && c3 != std::string::npos &&
                c1 > 0u && c2 > c1 + 1u && c3 > c2 + 1u && c3 + 1u < spec.size()) {
                wire_maps.push_back(WireMapArg{
                    spec.substr(0u, c1),
                    spec.substr(c1 + 1u, c2 - c1 - 1u),
                    spec.substr(c2 + 1u, c3 - c2 - 1u),
                    spec.substr(c3 + 1u),
                });
            } else {
                std::fprintf(stderr, "warning: ignoring malformed --wire-map=%s\n", spec.c_str());
            }
        } else if (arg.starts_with("--width=")) {
            win_w = static_cast<uint32_t>(std::max(320, parse_int_flag(arg, "--width=", 1280)));
        } else if (arg.starts_with("--height=")) {
            win_h = static_cast<uint32_t>(std::max(240, parse_int_flag(arg, "--height=", 720)));
        } else if (arg == "--fullscreen") {
            start_fullscreen = true;
        } else if (arg.starts_with("--renderer=")) {
            renderer_choice = parse_str_flag(arg, "--renderer=");
            if (renderer_choice != "sdl_gpu") {
                std::printf("[SDL3] --renderer=%s ignored; unified SDL_gpu backend is used\n",
                            renderer_choice.c_str());
            }
        } else if (arg == "--no-jit") {
            forbid_jit = true;
        } else if (arg == "--jit") {
            forbid_jit = !proscenia::target_allows_jit();
        } else if (arg.starts_with("--leanclr-aot-lib=")) {
            leanclr_aot_lib = parse_str_flag(arg, "--leanclr-aot-lib=");
        } else if (arg.starts_with("--mono-lib=")) {
            mono_lib = parse_str_flag(arg, "--mono-lib=");
        }
    }
    if (skip_splash && !explicit_min_loading) {
        min_loading_ms = 0;
    }

    auto probe_r = proscenia::probe_player_directory(game_dir);
    if (!probe_r) {
        std::fprintf(stderr, "error: probe failed: %s\n", probe_r.error().message.c_str());
        return 1;
    }
    const std::string data_dir = probe_r.value().data_dir_path;
    const std::string managed_dir = (fs::path(data_dir) / "Managed").string();
    const AppInfo app_info = read_app_info(data_dir, fs::path(game_dir).filename().string());

    const bool detected_il2cpp =
        (probe_r.value().scripting_backend == proscenia::DetectedScriptingBackend::Il2Cpp);
    const bool detected_win_ga =
        (probe_r.value().platform == proscenia::DetectedPlatform::Windows) ||
        (probe_r.value().game_assembly_path.size() >= 4u &&
         probe_r.value().game_assembly_path.ends_with(".dll"));
    bool use_il2cpp_native = false;
    bool use_il2cpp_wire = false;
    bool use_mono = false;
    if (backend_choice == "il2cpp-wire") {
        use_il2cpp_wire = true;
    } else if (backend_choice == "il2cpp") {
        use_il2cpp_native = true;
    } else if (backend_choice == "mono") {
        use_mono = true;
    } else if (backend_choice == "leanclr") {
        // Explicit Mono/LeanCLR backend.
    } else {
        if (detected_il2cpp) {
            if (detected_win_ga) {
                use_il2cpp_wire = true;
            } else {
                use_il2cpp_native = true;
            }
        }
    }
    const bool use_il2cpp = use_il2cpp_native || use_il2cpp_wire;
    if (!use_il2cpp && !use_mono && bcl_dir.empty()) {
        std::fprintf(stderr, "error: Mono/LeanCLR backend requires <bcl_dir> argument\n");
        return 2;
    }

    // 1. Initialize optional Steamworks provider + script host.
    proscenia::SteamworksDylibProvider steam_provider;
    if (!use_il2cpp) {
        (void)steam_provider.try_load_from_env();
        if (use_mono) {
#if defined(PROSCENIA_HAS_MONO)
            proscenia_mono_set_steamworks_provider(
                steam_provider.provider(),
                steam_provider.is_loaded() ? steam_provider.dylib_path().c_str() : nullptr);
#endif
        } else {
            proscenia_leanclr_set_steamworks_provider(steam_provider.provider());
        }
    }
    struct SteamProviderDetachGuard {
        bool is_mono = false;
        bool active = false;
        ~SteamProviderDetachGuard() {
            if (!active) return;
            if (is_mono) {
#if defined(PROSCENIA_HAS_MONO)
                proscenia_mono_set_steamworks_provider(nullptr, nullptr);
#endif
            } else {
                proscenia_leanclr_set_steamworks_provider(nullptr);
                proscenia_leanclr_shutdown_wire_dllhost();
            }
        }
    } steam_detach_guard{use_mono, !use_il2cpp};

    proscenia_script_host_t* host = nullptr;
    char err_buf[2048] = {};
    proscenia_error_buf_t err{err_buf, sizeof(err_buf)};
    const proscenia_script_backend_descriptor_t* desc = nullptr;
    if (use_il2cpp_wire) {
#if defined(PROSCENIA_HAS_IL2CPP_WIRE)
        if (!wire_dylib.empty()) {
            proscenia_il2cpp_wire_set_library_path(wire_dylib.c_str());
        }
        desc = proscenia_il2cpp_wire_backend_descriptor();
        std::printf("[BACKEND] Selected %s (%s)\n", desc->backend_name,
                    probe_r.value().game_assembly_path.c_str());
#else
        std::fprintf(stderr, "error: il2cpp-wire backend not compiled into this build\n");
        return 1;
#endif
    } else if (use_il2cpp_native) {
#if defined(PROSCENIA_HAS_IL2CPP)
        desc = proscenia_il2cpp_backend_descriptor();
        std::printf("[BACKEND] Selected %s (%s)\n", desc->backend_name,
                    probe_r.value().game_assembly_path.c_str());
#else
        std::fprintf(stderr, "error: IL2CPP backend not compiled into this build\n");
        return 1;
#endif
    } else if (use_mono) {
#if defined(PROSCENIA_HAS_MONO)
        if (!mono_lib.empty()) {
            proscenia_mono_set_library_path(mono_lib.c_str());
        }
        desc = proscenia_mono_backend_descriptor();
        std::printf("[BACKEND] Selected %s\n", desc->backend_name);
#else
        std::fprintf(stderr, "error: mono-jit backend not compiled into this build\n");
        return 1;
#endif
    } else {
        if (!leanclr_aot_lib.empty()) {
            proscenia_leanclr_set_aot_module_path(leanclr_aot_lib.c_str());
        }
        desc = proscenia_leanclr_backend_descriptor();
    }
    if (desc->create_host(&host, &err) != PROSCENIA_SCRIPT_OK) {
        std::fprintf(stderr, "error: create_host failed: %s\n", err_buf);
        return 1;
    }
    proscenia::Runtime runtime(host);
    proscenia::RuntimeConfig cfg{};
    cfg.forbid_jit = forbid_jit;
    cfg.managed_dir = managed_dir;
    cfg.bcl_dir = use_il2cpp ? probe_r.value().game_assembly_path : bcl_dir;
    cfg.game_data_dir = data_dir;
    if (auto r = runtime.initialize(cfg); !r) {
        std::fprintf(stderr, "error: runtime init failed: %s\n", r.error().message.c_str());
        host->vtable->destroy(host);
        return 1;
    }
    std::printf("[JIT] forbid_jit=%d (target_allows_jit=%d)\n", forbid_jit ? 1 : 0,
                proscenia::target_allows_jit() ? 1 : 0);
    if (!use_il2cpp && !use_mono && !wire_dylib.empty()) {
        const std::string eff_dir = wire_dll_dir.empty()
                                        ? (fs::path(data_dir) / "Plugins" / "x86_64").string()
                                        : wire_dll_dir;
        if (proscenia_leanclr_enable_wire_dllhost(wire_dylib.c_str(), eff_dir.c_str()) == 0) {
            std::printf("[WIRE] enabled dllhost=%s dir=%s\n", wire_dylib.c_str(), eff_dir.c_str());
            for (const auto& wm : wire_maps) {
                const int rc = proscenia_leanclr_register_wire_dll_export(
                    wm.key.c_str(), wm.dll.c_str(), wm.exp.c_str(), wm.sig.c_str());
                std::printf("[WIRE] map %s -> %s!%s (%s) rc=%d\n", wm.key.c_str(), wm.dll.c_str(),
                            wm.exp.c_str(), wm.sig.c_str(), rc);
            }
        } else {
            std::fprintf(stderr, "warning: failed to enable --wire-dllhost=%s\n",
                         wire_dylib.c_str());
        }
    }

    // 2. Initialize AssetDatabase and core managed assemblies.
    proscenia::AssetDatabase assets(data_dir);
    if (auto gi = assets.load_global_indices(); gi) {
        std::printf("[ASSETS] product=\"%s\" ResourceManager entries=%zu unity=%s\n",
                    app_info.product.c_str(), assets.resource_entry_count(),
                    probe_r.value().unity_version.raw.c_str());
    } else {
        std::printf("[ASSETS] load_global_indices skipped: %s\n", gi.error().message.c_str());
    }

    auto load_asm = [&](const std::string& name) -> proscenia_vm_assembly_t {
        proscenia_vm_assembly_t h = PROSCENIA_VM_HANDLE_NULL;
        err_buf[0] = '\0';
        if (host->vtable->load_assembly_bytes(host, name.c_str(), nullptr, 0, &h, &err) ==
            PROSCENIA_SCRIPT_OK) {
            runtime.register_loaded_assembly(name, h);
            return h;
        }
        return PROSCENIA_VM_HANDLE_NULL;
    };
    const proscenia_vm_assembly_t asm_core = load_asm("UnityEngine.CoreModule");
    const proscenia_vm_assembly_t asm_mscorlib = load_asm("mscorlib");

    proscenia::UnityObjectBridge obj_bridge;
    obj_bridge.set_app_identity(app_info.company, app_info.product);
    if (!persistent_dir_arg.empty() || !cache_dir_arg.empty() || !log_path_arg.empty()) {
        obj_bridge.set_storage_dirs(persistent_dir_arg, cache_dir_arg, log_path_arg);
    }
    obj_bridge.set_screen_size(static_cast<int32_t>(win_w), static_cast<int32_t>(win_h));
    if (auto br = obj_bridge.register_icalls(host, &assets, asm_core); !br) {
        std::fprintf(stderr, "error: UnityObjectBridge failed: %s\n", br.error().message.c_str());
        runtime.shutdown();
        host->vtable->destroy(host);
        return 1;
    }
    std::printf("[PATHS] company=\"%s\" product=\"%s\" data=\"%s\" streaming=\"%s\" "
                "persistent=\"%s\" cache=\"%s\" log=\"%s\"\n",
                obj_bridge.app_company_utf8().c_str(), obj_bridge.app_product_utf8().c_str(),
                obj_bridge.data_path_utf8().c_str(),
                obj_bridge.streaming_assets_path_utf8().c_str(),
                obj_bridge.persistent_data_path_utf8().c_str(),
                obj_bridge.temporary_cache_path_utf8().c_str(),
                obj_bridge.console_log_path_utf8().c_str());

    // 3. Initialize SDL3 window, input subsystem, and cross-platform RenderBackend.
    // On macOS, Spaces conflicts with non-resizable windows (unfocused creation and ignored
    // programmatic fullscreen); SDL3 safely ignores this hint on other platforms.
    (void)SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0");
    (void)SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::fprintf(stderr, "error: SDL_Init failed: %s\n", SDL_GetError());
        obj_bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
        return 1;
    }
    // Keep the window non-resizable so user drag-resizing cannot alter the viewport
    // aspect ratio or break Unity CanvasScaler / anchored UI layouts.
    // Start hidden until boot completes so the OS never sees an unresponsive visible window
    // during blocking GPU/Audio/Font/Scene initialization.
    const SDL_WindowFlags win_flags = SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
    const std::string title_str = app_info.product + " — Proscenia SDL3";
    SDL_Window* window =
        SDL_CreateWindow(title_str.c_str(), static_cast<int>(win_w), static_cast<int>(win_h),
                         win_flags);
    if (!window) {
        std::fprintf(stderr, "error: SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        obj_bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
        return 1;
    }
    (void)SDL_SetWindowResizable(window, false);
    (void)SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    bool window_shown = false;
    int32_t pending_fs_mode = start_fullscreen ? 1 : 3;
    if (start_fullscreen) {
        obj_bridge.set_fullscreen_mode(1);
    }

    int init_fb_w = static_cast<int>(win_w);
    int init_fb_h = static_cast<int>(win_h);
    (void)SDL_GetWindowSizeInPixels(window, &init_fb_w, &init_fb_h);
    const uint32_t fb_w = static_cast<uint32_t>(std::max(1, init_fb_w));
    const uint32_t fb_h = static_cast<uint32_t>(std::max(1, init_fb_h));

    // Lock the logical canvas resolution and aspect ratio across windowed and fullscreen modes.
    // On non-matching displays (e.g. 16:10 MacBook or 21:9 ultrawide in fullscreen), the game
    // renders at exact locked aspect ratio into an offscreen target and presents centered with
    // black letterbox/pillarbox bars so Unity CanvasScaler and anchored layouts never distort.
    uint32_t locked_canvas_w = win_w;
    uint32_t locked_canvas_h = win_h;
    constexpr uint32_t kMaxRtDim = 4096u;
    proscenia::AspectFitPresentation last_pres = proscenia::compute_aspect_fit_presentation(
        fb_w, fb_h, locked_canvas_w, locked_canvas_h, kMaxRtDim);
    uint32_t last_render_w = last_pres.render_width;
    uint32_t last_render_h = last_pres.render_height;
    obj_bridge.set_screen_size(static_cast<int32_t>(last_render_w),
                               static_cast<int32_t>(last_render_h));

    auto apply_windowed_aspect_size = [&](uint32_t req_w, uint32_t req_h, bool force_recenter) {
        int32_t max_w = 0, max_h = 0;
        SDL_Rect usable{};
        if (const SDL_DisplayID did = SDL_GetDisplayForWindow(window);
            did != 0 && SDL_GetDisplayUsableBounds(did, &usable)) {
            max_w = usable.w;
            max_h = usable.h;
        }
        int32_t target_w = static_cast<int32_t>(req_w);
        int32_t target_h = static_cast<int32_t>(req_h);
        proscenia::compute_aspect_fit_window_size(target_w, target_h, max_w, max_h, target_w,
                                                  target_h);
        int cur_pt_w = 0, cur_pt_h = 0;
        (void)SDL_GetWindowSize(window, &cur_pt_w, &cur_pt_h);
        if (force_recenter || cur_pt_w != target_w || cur_pt_h != target_h) {
            (void)SDL_SetWindowSize(window, target_w, target_h);
            (void)SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        }
    };

    int32_t last_applied_fs_mode = start_fullscreen ? 1 : 3;
    auto apply_window_mode = [&](int32_t fs_mode) {
        const bool is_fs = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0u;
        if (fs_mode != 3) {
            if (!is_fs) {
                (void)SDL_SetWindowFullscreen(window, true);
            }
        } else {
            const bool was_fs = is_fs || (last_applied_fs_mode != 3);
            if (is_fs) {
                (void)SDL_SetWindowFullscreen(window, false);
            }
            apply_windowed_aspect_size(locked_canvas_w, locked_canvas_h, was_fs);
        }
        last_applied_fs_mode = fs_mode;
    };
    obj_bridge.set_screen_mode_callback([&](int32_t req_w, int32_t req_h, int32_t fs_mode) {
        if (req_w >= 320 && req_h >= 240 &&
            (static_cast<uint32_t>(req_w) != last_render_w ||
             static_cast<uint32_t>(req_h) != last_render_h)) {
            locked_canvas_w = static_cast<uint32_t>(req_w);
            locked_canvas_h = static_cast<uint32_t>(req_h);
        }
        std::printf("[SCREEN] SetResolution %dx%d mode=%d (locked=%ux%u)\n", req_w, req_h, fs_mode,
                    locked_canvas_w, locked_canvas_h);
        pending_fs_mode = fs_mode;
        if (window_shown && (max_frames == 0 || start_fullscreen)) {
            apply_window_mode(fs_mode);
        }
        int cur_w_px = static_cast<int>(fb_w);
        int cur_h_px = static_cast<int>(fb_h);
        (void)SDL_GetWindowSizeInPixels(window, &cur_w_px, &cur_h_px);
        last_pres = proscenia::compute_aspect_fit_presentation(
            static_cast<uint32_t>(std::max(1, cur_w_px)),
            static_cast<uint32_t>(std::max(1, cur_h_px)), locked_canvas_w, locked_canvas_h,
            kMaxRtDim);
        last_render_w = last_pres.render_width;
        last_render_h = last_pres.render_height;
        obj_bridge.set_screen_size(static_cast<int32_t>(last_render_w),
                                   static_cast<int32_t>(last_render_h));
    });

    std::unique_ptr<proscenia::RenderBackend> renderer_owner;
    proscenia::SdlGpuRenderBackend* sdl_gpu_ptr = nullptr;
    proscenia::TextureHandle game_rt = proscenia::kNullTextureHandle;
    uint32_t game_rt_w = 0u;
    uint32_t game_rt_h = 0u;
    auto cleanup_window = [&]() {
        if (renderer_owner && game_rt != proscenia::kNullTextureHandle) {
            renderer_owner->destroy_texture(game_rt);
            game_rt = proscenia::kNullTextureHandle;
        }
        renderer_owner.reset();
        SDL_DestroyWindow(window);
        SDL_Quit();
        obj_bridge.release_all(host);
        runtime.shutdown();
        host->vtable->destroy(host);
    };

#if defined(PROSCENIA_HAS_SDL_GPU)
    {
        auto gpu = std::make_unique<proscenia::SdlGpuRenderBackend>();
        if (auto r = gpu->initialize(fb_w, fb_h); !r) {
            std::fprintf(stderr, "error: SDL_gpu init failed: %s\n", r.error().message.c_str());
            cleanup_window();
            return 1;
        }
        if (auto r = gpu->attach_window(window); !r) {
            std::fprintf(stderr, "error: SDL_gpu attach_window failed: %s\n",
                         r.error().message.c_str());
            cleanup_window();
            return 1;
        }
        sdl_gpu_ptr = gpu.get();
        renderer_owner = std::move(gpu);
    }
#endif
    if (!renderer_owner) {
        auto null_r = std::make_unique<proscenia::NullRenderBackend>();
        (void)null_r->initialize(fb_w, fb_h);
        renderer_owner = std::move(null_r);
    }
    proscenia::RenderBackend& renderer = *renderer_owner;
    std::printf("[SDL3] window=%dx%d pixels=%ux%u renderer=%s\n", static_cast<int>(win_w),
                static_cast<int>(win_h), fb_w, fb_h, std::string(renderer.name()).c_str());

    // 4. Initialize cross-platform SdlAudioBackend + optional Vorbis setup headers.
    proscenia::SdlAudioBackend audio;
    bool audio_ready = false;
    if (auto ar = audio.initialize(); ar) {
        audio_ready = true;
        std::printf("[AUDIO] SDL3 AudioStream ready (silent=%d)\n", silent ? 1 : 0);
    } else {
        std::printf("[AUDIO] init skipped: %s\n", ar.error().message.c_str());
    }
    if (audio_ready && !silent) {
        obj_bridge.set_audio_backend(&audio);
    }
#if defined(PROSCENIA_HAS_STB_VORBIS)
    const auto setup_headers = load_vorbis_headers(vorbis_dir);
    std::printf("[AUDIO] vorbis setup headers: builtin=%zu override=%zu\n",
                proscenia::builtin_fsb5_vorbis_setup_header_count(), setup_headers.size());
#endif

    // 5. Wire platform image/font/texture/audio callbacks into PlayerFrameRenderer.
    uint64_t tex_bound_events = 0;
#if defined(PROSCENIA_HAS_OPUS)
    const proscenia_opus_decoder_ops_t opus_ops{
        proscenia::ogg_opus_load,
        proscenia::ogg_opus_info,
        proscenia::ogg_opus_read,
        proscenia::ogg_opus_seek,
        proscenia::ogg_opus_free,
    };
    proscenia_leanclr_set_opus_decoder(&opus_ops);
#if defined(PROSCENIA_HAS_MONO)
    const proscenia_mono_opus_ops_t mono_opus_ops{
        proscenia::ogg_opus_load,
        proscenia::ogg_opus_info,
        proscenia::ogg_opus_read,
        proscenia::ogg_opus_seek,
        proscenia::ogg_opus_free,
    };
    proscenia_mono_set_opus_decoder(&mono_opus_ops);
#endif
    std::printf("[AUDIO] Ogg Opus decoder enabled\n");
#endif

    proscenia::PlayerRendererConfig render_cfg{};
    render_cfg.max_texture_dim = 16384u;
    render_cfg.max_rt_dim = 4096u;
    render_cfg.flip_rt_v = false;
    render_cfg.bg_cover_close_aspect = false;
    render_cfg.min_loading_ms = min_loading_ms;

    // Use cross-platform stb_image + optional libwebp unconditionally for all image decoding.
    proscenia_leanclr_set_image_decoder(proscenia::decode_image_rgba8_strided);
#if defined(PROSCENIA_HAS_MONO)
    proscenia_mono_set_image_decoder(proscenia::decode_image_rgba8_strided);
#endif
    obj_bridge.set_image_decode_callback(proscenia::decode_image_rgba8);

    proscenia::TextRasterizerOps text_ops{};
#if defined(PROSCENIA_HAS_FREETYPE)
    proscenia::FreeTypeTextRasterizer ft_rasterizer;
    const size_t font_count = ft_rasterizer.load_embedded_fonts(assets);
    std::printf("[FONT] FreeType registered %zu embedded font faces (%zu keys, %zu fallback fonts)\n",
                font_count, ft_rasterizer.registered_font_key_count(),
                ft_rasterizer.fallback_font_count());
    text_ops = ft_rasterizer.make_text_ops();
#endif

    proscenia::PlayerFrameRenderer frame_renderer(assets, obj_bridge, render_cfg,
                                                  std::move(text_ops));
    int frame_idx = 0;
    if (sdl_gpu_ptr) {
        obj_bridge.set_screen_readback_callback(
            [sdl_gpu_ptr, &last_pres](uint32_t& out_w, uint32_t& out_h,
                                      std::vector<uint8_t>& out_rgba) -> bool {
                if (!sdl_gpu_ptr->capture_last_frame_rgba8(out_w, out_h, out_rgba)) {
                    return false;
                }
                if (last_pres.letterboxed && out_w > 0u && out_h > 0u) {
                    const uint32_t rx0 = static_cast<uint32_t>(
                        std::clamp(std::floor(last_pres.present_rect.x), 0.0f,
                                   static_cast<float>(out_w - 1u)));
                    const uint32_t ry0 = static_cast<uint32_t>(
                        std::clamp(std::floor(last_pres.present_rect.y), 0.0f,
                                   static_cast<float>(out_h - 1u)));
                    const uint32_t rw = std::min<uint32_t>(
                        out_w - rx0,
                        static_cast<uint32_t>(std::max(1.0f, std::round(last_pres.present_rect.width))));
                    const uint32_t rh = std::min<uint32_t>(
                        out_h - ry0,
                        static_cast<uint32_t>(std::max(1.0f, std::round(last_pres.present_rect.height))));
                    if (rw > 0u && rh > 0u && (rw < out_w || rh < out_h) &&
                        out_rgba.size() >= static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 4u) {
                        std::vector<uint8_t> cropped(static_cast<size_t>(rw) *
                                                     static_cast<size_t>(rh) * 4u);
                        const size_t src_stride = static_cast<size_t>(out_w) * 4u;
                        const size_t dst_stride = static_cast<size_t>(rw) * 4u;
                        for (uint32_t y = 0; y < rh; ++y) {
                            std::memcpy(cropped.data() + static_cast<size_t>(y) * dst_stride,
                                        out_rgba.data() +
                                            static_cast<size_t>(ry0 + y) * src_stride +
                                            static_cast<size_t>(rx0) * 4u,
                                        dst_stride);
                        }
                        out_rgba = std::move(cropped);
                        out_w = rw;
                        out_h = rh;
                    }
                }
                return true;
            });
        obj_bridge.set_camera_render_callback(
            [&](const proscenia::NativeAssetObject& cam,
                proscenia::NativeAssetObject& target_rt) -> bool {
                return frame_renderer.render_camera_to_rt(renderer, host, cam, target_rt,
                                                          frame_idx);
            });
    }
    obj_bridge.set_texture_destroyed_callback(
        [&](const proscenia::NativeAssetObject& obj) {
            frame_renderer.evict_texture(renderer, &obj);
        });
    obj_bridge.set_bundle_unloaded_callback(
        [&](const std::string& file_key, bool unload_all) {
            if (unload_all) {
                (void)frame_renderer.evict_textures_for_file(renderer, file_key);
                (void)assets.unregister_bundle_file(file_key);
            }
        });
    obj_bridge.set_texture_bound_callback(
        [&](const proscenia::NativeAssetObject& mat, int32_t name_id,
            const proscenia::NativeAssetObject& tex) {
            ++tex_bound_events;
            frame_renderer.enqueue_texture(proscenia::BoundTextureRequest{
                tex.file_key, tex.path_id, name_id, (mat.instance_id != 0) ? &mat : nullptr,
                tex.rt_width, tex.rt_height, tex.name_utf8});
        });

    uint64_t audio_play_events = 0;
    uint64_t audio_voices_started = 0;
    std::unordered_map<int32_t, uint64_t> source_voices;
    std::unordered_map<int32_t, std::vector<uint64_t>> source_oneshot_voices;
    constexpr size_t kMaxOneshotVoicesPerSource = 16u;
    auto record_oneshot_voice = [&](int32_t src_id, uint64_t vid) {
        if (src_id == 0 || vid == 0u) return;
        auto& vec = source_oneshot_voices[src_id];
        if (vec.size() >= kMaxOneshotVoicesPerSource) {
            vec.erase(vec.begin());
        }
        vec.push_back(vid);
    };
    struct ActiveAudioStream {
        uint64_t voice_id = 0;
        const proscenia::NativeAssetObject* clip = nullptr;
        uint32_t channels = 2;
    };
    std::unordered_map<int32_t, ActiveAudioStream> active_streams;
    std::vector<float> stream_scratch;

    obj_bridge.set_audio_play_callback(
        [&](const proscenia::NativeAssetObject& src, const proscenia::NativeAssetObject& clip,
            bool loop, float volume, bool one_shot) {
            ++audio_play_events;
            std::printf("[AUDIO] play clip=\"%s\" (%s#%lld) len=%.2fs %dHz %dch "
                        "loop=%d vol=%.2f one_shot=%d stream=%d\n",
                        clip.name_utf8.c_str(), clip.file_key.c_str(),
                        static_cast<long long>(clip.path_id), clip.audio_length,
                        clip.audio_frequency, clip.audio_channels, loop ? 1 : 0, volume,
                        one_shot ? 1 : 0, clip.audio_is_stream ? 1 : 0);
            if (audio_ready && clip.file_key.empty() && clip.audio_is_stream &&
                clip.audio_frequency > 0 && clip.audio_channels > 0) {
                if (!one_shot) {
                    if (auto prev = source_voices.find(src.instance_id);
                        prev != source_voices.end()) {
                        audio.stop_voice(prev->second);
                        source_voices.erase(prev);
                    }
                    if (auto prev_s = active_streams.find(src.instance_id);
                        prev_s != active_streams.end()) {
                        audio.stop_voice(prev_s->second.voice_id);
                        active_streams.erase(prev_s);
                    }
                }
                const float eff_gain = silent ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
                auto vr = audio.create_pcm_stream(static_cast<uint32_t>(clip.audio_frequency),
                                                  static_cast<uint32_t>(clip.audio_channels),
                                                  eff_gain);
                if (vr && vr.value() != 0u) {
                    const uint64_t vid = vr.value();
                    uint32_t prefilled = 0;
                    float peak = 0.0f;
                    for (int k = 0; k < 4; ++k) {
                        if (audio.stream_free_frames(vid) < 4096u) break;
                        if (!obj_bridge.invoke_audio_pcm_reader(host, clip, 4096u,
                                                                stream_scratch) ||
                            stream_scratch.empty()) {
                            break;
                        }
                        for (float sample_f : stream_scratch) {
                            const float a = std::fabs(sample_f);
                            if (a > peak) peak = a;
                        }
                        audio.push_pcm_stream_f32(vid, stream_scratch);
                        prefilled += static_cast<uint32_t>(
                            stream_scratch.size() / static_cast<size_t>(clip.audio_channels));
                    }
                    if (prefilled > 0u) {
                        ++audio_voices_started;
                        if (src.instance_id != 0) {
                            active_streams[src.instance_id] = ActiveAudioStream{
                                vid, &clip, static_cast<uint32_t>(clip.audio_channels)};
                        }
                        std::printf("[AUDIO] started stream voice=%llu %dHz %dch "
                                    "prefilled=%u peak=%.3f gain=%.2f\n",
                                    static_cast<unsigned long long>(vid), clip.audio_frequency,
                                    clip.audio_channels, prefilled, peak, eff_gain);
                    } else {
                        audio.stop_voice(vid);
                        std::printf("[AUDIO] stream prefill returned empty for \"%s\"\n",
                                    clip.name_utf8.c_str());
                    }
                } else if (!vr) {
                    std::printf("[AUDIO] create_pcm_stream failed: %s\n",
                                vr.error().message.c_str());
                }
                return;
            }
#if defined(PROSCENIA_HAS_STB_VORBIS)
            if (!audio_ready || clip.file_key.empty() || clip.path_id == 0) return;
            auto sf_r = assets.load_file(clip.file_key);
            if (!sf_r) return;
            auto ref_r = assets.find_object(*sf_r.value(), clip.path_id);
            if (!ref_r) return;
            auto meta_r = proscenia::decode_audio_clip_meta(ref_r.value().payload,
                                                            sf_r.value()->file.header.big_endian);
            if (!meta_r) return;
            const auto& meta = meta_r.value();
            auto slice_r = assets.read_stream_slice(meta.resource_source, meta.resource_offset,
                                                    meta.resource_size);
            if (!slice_r) {
                std::printf("[AUDIO] stream read failed: %s\n", slice_r.error().message.c_str());
                return;
            }
            auto bank_r = proscenia::Fsb5Bank::parse(slice_r.value());
            if (!bank_r || bank_r.value().samples.empty()) {
                std::printf("[AUDIO] FSB5 parse failed for \"%s\"\n", meta.name.c_str());
                return;
            }
            const auto& bank = bank_r.value();
            const size_t sidx = (meta.subsound_index >= 0 &&
                                 static_cast<size_t>(meta.subsound_index) < bank.samples.size())
                                    ? static_cast<size_t>(meta.subsound_index)
                                    : 0u;
            const auto& sample = bank.samples[sidx];
            if (!sample.has_vorbis_meta) {
                std::printf("[AUDIO] missing vorbis metadata for \"%s\"\n", meta.name.c_str());
                return;
            }
            if (bank.data_section_offset + sample.data_offset + sample.data_size >
                slice_r.value().size()) {
                std::printf("[AUDIO] truncated FSB5 sample data for \"%s\"\n", meta.name.c_str());
                return;
            }
            std::span<const uint8_t> setup_header;
            if (auto hit = setup_headers.find(sample.vorbis_crc32); hit != setup_headers.end()) {
                setup_header = hit->second;
            } else if (auto builtin =
                           proscenia::lookup_builtin_fsb5_vorbis_setup_header(sample.vorbis_crc32);
                       builtin.has_value()) {
                setup_header = builtin.value();
            } else {
                std::printf("[AUDIO] missing vorbis header crc=0x%08x for \"%s\"\n",
                            sample.vorbis_crc32, meta.name.c_str());
                return;
            }
            const std::span<const uint8_t> payload(
                slice_r.value().data() + bank.data_section_offset + sample.data_offset,
                sample.data_size);
            auto ogg_r = proscenia::rebuild_fsb5_vorbis_to_ogg(sample, payload, setup_header);
            if (!ogg_r) {
                std::printf("[AUDIO] ogg rebuild failed: %s\n", ogg_r.error().message.c_str());
                return;
            }
            int ch = 0, rate = 0;
            short* pcm = nullptr;
            const int frames = stb_vorbis_decode_memory(
                ogg_r.value().data(), static_cast<int>(ogg_r.value().size()), &ch, &rate, &pcm);
            if (frames <= 0 || !pcm) {
                std::printf("[AUDIO] stb_vorbis decode failed for \"%s\"\n", meta.name.c_str());
                return;
            }
            if (!one_shot) {
                if (auto prev = source_voices.find(src.instance_id); prev != source_voices.end()) {
                    audio.stop_voice(prev->second);
                    source_voices.erase(prev);
                }
            }
            proscenia::PcmAudioBuffer buf{};
            buf.sample_rate = static_cast<uint32_t>(rate);
            buf.channels = static_cast<uint32_t>(ch);
            buf.samples = std::span<const int16_t>(
                pcm, static_cast<size_t>(frames) * static_cast<size_t>(ch));
            buf.loop = loop;
            buf.gain = silent ? 0.0f : std::clamp(volume, 0.0f, 1.0f);
            auto vr = audio.play_pcm_s16(buf);
            std::free(pcm);
            if (vr) {
                ++audio_voices_started;
                if (src.instance_id != 0) {
                    if (!one_shot) {
                        source_voices[src.instance_id] = vr.value();
                    } else {
                        record_oneshot_voice(src.instance_id, vr.value());
                    }
                }
                std::printf("[AUDIO] started voice=%llu rate=%d ch=%d frames=%d loop=%d "
                            "gain=%.2f\n",
                            static_cast<unsigned long long>(vr.value()), rate, ch, frames,
                            loop ? 1 : 0, buf.gain);
            } else {
                std::printf("[AUDIO] play_pcm_s16 failed: %s\n", vr.error().message.c_str());
            }
#else
            (void)src;
            (void)one_shot;
#endif
        });

    obj_bridge.set_audio_stop_callback([&](const proscenia::NativeAssetObject& src) {
        if (auto it = source_voices.find(src.instance_id); it != source_voices.end()) {
            if (audio_ready) audio.stop_voice(it->second);
            source_voices.erase(it);
            std::printf("[AUDIO] stopped source=%d\n", src.instance_id);
        }
        if (auto it = source_oneshot_voices.find(src.instance_id);
            it != source_oneshot_voices.end()) {
            if (audio_ready) {
                for (uint64_t vid : it->second) audio.stop_voice(vid);
            }
            source_oneshot_voices.erase(it);
        }
        if (auto it = active_streams.find(src.instance_id); it != active_streams.end()) {
            if (audio_ready) audio.stop_voice(it->second.voice_id);
            active_streams.erase(it);
            std::printf("[AUDIO] stopped stream source=%d\n", src.instance_id);
        }
    });
    obj_bridge.set_audio_volume_callback(
        [&](const proscenia::NativeAssetObject& src, float effective_volume) {
            if (!audio_ready || silent) return;
            const float g = std::clamp(effective_volume, 0.0f, 1.0f);
            if (auto it = source_voices.find(src.instance_id); it != source_voices.end()) {
                audio.set_voice_gain(it->second, g);
            }
            if (auto it = source_oneshot_voices.find(src.instance_id);
                it != source_oneshot_voices.end()) {
                for (uint64_t vid : it->second) audio.set_voice_gain(vid, g);
            }
            if (auto it = active_streams.find(src.instance_id); it != active_streams.end()) {
                audio.set_voice_gain(it->second.voice_id, g);
            }
        });

    // 6. Wire generic UnitySynchronizationContext, Awaitable, and Thread.Sleep.
    proscenia_vm_class_t cls_sync = 0, cls_aw = 0, cls_thread = 0;
    proscenia_vm_method_t m_sync_init = 0, m_sync_exec = 0;
    proscenia_vm_method_t m_aw_upd = 0, m_aw_eof = 0;
    proscenia_vm_method_t m_sleep = 0;

    if (host->vtable->find_class(host, asm_core, "UnityEngine", "UnitySynchronizationContext",
                                 &cls_sync) == PROSCENIA_SCRIPT_OK) {
        if (host->vtable->find_method(host, cls_sync, "InitializeSynchronizationContext", 0u,
                                      &m_sync_init) == PROSCENIA_SCRIPT_OK) {
            (void)host->vtable->invoke_method(host, m_sync_init, PROSCENIA_VM_HANDLE_NULL, 0u,
                                              nullptr, nullptr, &err);
        }
        (void)host->vtable->find_method(host, cls_sync, "ExecuteTasks", 0u, &m_sync_exec);
    }
    {
        proscenia_vm_class_t cls_sc = 0;
        proscenia_vm_method_t m_cur = 0, m_set_sc = 0;
        if (host->vtable->find_class(host, asm_mscorlib, "System.Threading",
                                     "SynchronizationContext", &cls_sc) == PROSCENIA_SCRIPT_OK &&
            host->vtable->find_method(host, cls_sc, "get_Current", 0u, &m_cur) ==
                PROSCENIA_SCRIPT_OK &&
            host->vtable->find_class(host, asm_core, "UnityEngine", "Awaitable", &cls_aw) ==
                PROSCENIA_SCRIPT_OK) {
            (void)host->vtable->find_method(host, cls_aw, "OnUpdate", 0u, &m_aw_upd);
            (void)host->vtable->find_method(host, cls_aw, "OnEndOfFrame", 0u, &m_aw_eof);
            if (host->vtable->find_method(host, cls_aw, "SetSynchronizationContext", 1u,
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
    }
    if (host->vtable->find_class(host, asm_mscorlib, "System.Threading", "Thread", &cls_thread) ==
        PROSCENIA_SCRIPT_OK) {
        (void)host->vtable->find_method(host, cls_thread, "Sleep", 1u, &m_sleep);
    }

    // 7. Generic manifest-driven Unity player boot (RuntimeInitializeOnLoads.json + level0).
    std::vector<proscenia::RuntimeInitEntry> init_entries;
    const std::string init_json_path =
        (fs::path(data_dir) / "RuntimeInitializeOnLoads.json").string();
    if (auto ri = proscenia::load_runtime_initialize_on_loads(init_json_path); ri) {
        init_entries = std::move(ri.value());
        std::unordered_set<std::string> seen_asms;
        for (const auto& entry : init_entries) {
            if (!entry.assembly_name.empty() && seen_asms.insert(entry.assembly_name).second) {
                (void)load_asm(entry.assembly_name);
            }
        }
        std::printf("[BOOT] RuntimeInitializeOnLoads.json entries=%zu assemblies=%zu\n",
                    init_entries.size(), seen_asms.size());
    } else {
        std::printf("[BOOT] RuntimeInitializeOnLoads.json unavailable: %s\n",
                    ri.error().message.c_str());
    }

    size_t init_invoked_total = 0;
    auto run_init_phase = [&](proscenia::RuntimeInitLoadType phase) {
        if (init_entries.empty()) return;
        auto r = runtime.dispatch_runtime_init_phase(init_entries, phase, true);
        if (r) {
            init_invoked_total += r.value();
            std::printf("[BOOT] phase=%s invoked=%zu\n",
                        proscenia::runtime_init_load_type_name(static_cast<int32_t>(phase)),
                        r.value());
        }
    };

    run_init_phase(proscenia::RuntimeInitLoadType::SubsystemRegistration);
    run_init_phase(proscenia::RuntimeInitLoadType::AfterAssembliesLoaded);
    run_init_phase(proscenia::RuntimeInitLoadType::BeforeSplashScreen);
    const size_t scene_gos = obj_bridge.materialize_scene(host, "level0");
    std::printf("[BOOT] level0 materialized GameObjects=%zu\n", scene_gos);
    run_init_phase(proscenia::RuntimeInitLoadType::BeforeSceneLoad);
    (void)runtime.step_frame(1.0f / 60.0f);
    obj_bridge.awaken_instantiated_behaviours(host);
    run_init_phase(proscenia::RuntimeInitLoadType::AfterSceneLoad);
    obj_bridge.awaken_instantiated_behaviours(host);

    // 8. Unified cross-platform SDL3 event & render loop.
    const auto t0 = std::chrono::steady_clock::now();
    const double boot_init_ms =
        std::chrono::duration<double, std::milli>(t0 - proc_t0).count();
    struct FramePerfSample {
        double total_ms = 0.0;
        double script_ms = 0.0;
        double render_ms = 0.0;
        double present_ms = 0.0;
    };
    std::vector<FramePerfSample> frame_perf;
    if (perf_phases) {
        frame_perf.reserve(max_frames > 0 ? static_cast<size_t>(max_frames) : 2048u);
    }
    auto last_frame_t = t0;
    constexpr double kSplashDurationMs = 1200.0;
    bool splash_active = !skip_splash;
    double splash_elapsed_ms = 0.0;
    bool quit_requested = false;
    bool app_quit_triggered = false;
    int app_exit_code = 0;
    auto check_app_quit = [&]() -> bool {
        if (!obj_bridge.quit_requested()) return false;
        const int32_t code = obj_bridge.quit_exit_code();
        if (ignore_quit) {
            std::printf("[QUIT] ignored via --ignore-quit (exitCode=%d)\n", code);
            obj_bridge.clear_quit_requested();
            return false;
        }
        quit_requested = true;
        app_quit_triggered = true;
        app_exit_code = static_cast<int>(code);
        return true;
    };
    std::vector<UiHitEntry> ui_hits;
    const proscenia::NativeAssetObject* active_slider_comp = nullptr;
    proscenia::Rect active_slider_rect{};
    int32_t active_slider_dir = 0;
    const proscenia::NativeAssetObject* pressed_primary_comp = nullptr;
    bool pressed_primary_is_slider = false;
    std::string pressed_primary_name;
    const proscenia::NativeAssetObject* auto_pressed_primary_comp = nullptr;
    bool auto_pressed_primary_is_slider = false;
    std::string auto_pressed_primary_name;
    const proscenia::NativeAssetObject* hovered_go = nullptr;
    std::vector<const proscenia::NativeAssetObject*> hovered_comps;
    bool mouse_inside_window = false;
    float last_canvas_mx = 0.0f;
    float last_canvas_my = 0.0f;
    std::vector<const proscenia::NativeAssetObject*> active_pointer_comps;
    std::vector<const proscenia::NativeAssetObject*> auto_pointer_comps;
    int auto_release_frame = -1;
    float auto_release_x = 0.0f;
    float auto_release_y = 0.0f;
    uint64_t button_clicks = 0;
    bool last_managed_ui_input = false;
    size_t last_ui_quads = 0;
    size_t last_ui_texts = 0;
    size_t last_buttons = 0;
    size_t last_nine_slices = 0;
    bool invoke_beh_done = false;
    int async_pump_errs = 0;

    auto update_hover_state = [&](float gx, float gy_top, bool inside) {
        const bool managed_ui = obj_bridge.has_active_input_system_ui_module();
        if (managed_ui != last_managed_ui_input) {
            last_managed_ui_input = managed_ui;
            std::printf("[UI] input_router=%s\n", managed_ui ? "managed_input_system" : "host");
        }
        const proscenia::NativeAssetObject* next_go = nullptr;
        std::vector<const proscenia::NativeAssetObject*> next_comps;
        if (inside && !splash_active && !managed_ui) {
            auto hovered = proscenia::collect_ui_hover_comps(ui_hits, gx, gy_top);
            for (const auto* c : hovered) {
                if (!c || !obj_bridge.is_object_alive(c)) continue;
                if ((c->is_button || c->is_toggle || c->is_dropdown || c->is_slider) &&
                    !obj_bridge.is_selectable_interactable(host, c)) {
                    continue;
                }
                if (!next_go) next_go = c->owner_go;
                next_comps.push_back(c);
            }
        }
        if (next_go == hovered_go && next_comps == hovered_comps) {
            bool all_alive = true;
            for (const auto* c : hovered_comps) {
                if (!obj_bridge.is_object_alive(c)) {
                    all_alive = false;
                    break;
                }
            }
            if (all_alive) return;
        }
        std::vector<const proscenia::NativeAssetObject*> prev_comps = std::move(hovered_comps);
        hovered_go = next_go;
        hovered_comps = std::move(next_comps);
        // Always send OnPointerExit to any component leaving hover (even if it vanished from
        // ui_hits due to a modal, CanvasGroup toggle, move, or disable), guarding liveness.
        for (const auto* prev_c : prev_comps) {
            if (!obj_bridge.is_object_alive(prev_c)) continue;
            const bool staying =
                std::find(hovered_comps.begin(), hovered_comps.end(), prev_c) !=
                hovered_comps.end();
            if (staying) continue;
            err_buf[0] = '\0';
            (void)obj_bridge.invoke_pointer_handler(host, prev_c, &err, 0x10u);
        }
        for (const auto* cur_c : hovered_comps) {
            if (!obj_bridge.is_object_alive(cur_c)) continue;
            const bool already =
                std::find(prev_comps.begin(), prev_comps.end(), cur_c) != prev_comps.end();
            if (already) continue;
            err_buf[0] = '\0';
            (void)obj_bridge.invoke_pointer_handler(host, cur_c, &err, 0x01u);
        }
    };

    auto dispatch_pointer_down = [&](float mx, float my_top, bool is_auto,
                                     std::vector<const proscenia::NativeAssetObject*>& out_comps) -> bool {
        out_comps.clear();
        auto& p_comp = is_auto ? auto_pressed_primary_comp : pressed_primary_comp;
        auto& p_is_slider = is_auto ? auto_pressed_primary_is_slider : pressed_primary_is_slider;
        auto& p_name = is_auto ? auto_pressed_primary_name : pressed_primary_name;
        p_comp = nullptr;
        p_is_slider = false;
        p_name.clear();
        const auto hit = resolve_ui_click_target(ui_hits, mx, my_top);
        const char* tag = is_auto ? "auto " : "";
        if (hit.blocked) {
            std::printf("[UI] %sClick blocked by \"%s\"\n", tag, hit.blocked_name.c_str());
            obj_bridge.clear_event_system_selection(host);
            return true;
        }
        if (!hit.hit) {
            obj_bridge.clear_event_system_selection(host);
            return false;
        }
        if (hit.primary_comp) {
            if (!obj_bridge.is_selectable_interactable(host, hit.primary_comp)) {
                obj_bridge.clear_event_system_selection(host);
                return true;
            }
            err_buf[0] = '\0';
            (void)obj_bridge.invoke_pointer_handler(host, hit.primary_comp, &err, 0x02u);
            p_comp = hit.primary_comp;
            p_is_slider = hit.primary_slider;
            p_name = hit.hit_name;
            if (hit.primary_slider) {
                if (!is_auto) {
                    active_slider_comp = hit.primary_comp;
                    active_slider_rect = hit.primary_value_rect;
                    active_slider_dir = hit.primary_slider_dir;
                }
                const bool has_span = (hit.primary_slider_dir == 2 || hit.primary_slider_dir == 3)
                                          ? (hit.primary_value_rect.height > 1.0f)
                                          : (hit.primary_value_rect.width > 1.0f);
                bool ok = false;
                if (has_span) {
                    const float vnorm = compute_slider_norm(hit.primary_value_rect,
                                                            hit.primary_slider_dir, mx, my_top);
                    err_buf[0] = '\0';
                    ok = obj_bridge.invoke_slider_set(host, hit.primary_comp, vnorm, &err);
                }
                ++button_clicks;
                std::printf("[UI] %sSlider.value name=\"%s\" ok=%d %s\n", tag,
                            hit.hit_name.c_str(), ok ? 1 : 0, err_buf);
            } else {
                std::printf("[UI] %sButton.Down name=\"%s\"\n", tag, hit.hit_name.c_str());
            }
            for (const auto* sib : hit.pointer_comps) {
                if (sib == hit.primary_comp) continue;
                err_buf[0] = '\0';
                (void)obj_bridge.invoke_pointer_handler(host, sib, &err, 0x02u);
                out_comps.push_back(sib);
            }
        } else {
            for (const auto* sib : hit.pointer_comps) {
                err_buf[0] = '\0';
                const bool ok = obj_bridge.invoke_pointer_handler(host, sib, &err, 0x02u);
                out_comps.push_back(sib);
                ++button_clicks;
                std::printf("[UI] %sPointer.Down name=\"%s\" ok=%d %s\n", tag, hit.hit_name.c_str(),
                            ok ? 1 : 0, err_buf);
            }
        }
        return true;
    };

    auto dispatch_pointer_up = [&](float mx, float my_top,
                                   std::vector<const proscenia::NativeAssetObject*>& comps,
                                   bool is_auto) {
        const auto up_hit = resolve_ui_click_target(ui_hits, mx, my_top);
        const char* tag = is_auto ? "auto " : "";
        auto& p_comp = is_auto ? auto_pressed_primary_comp : pressed_primary_comp;
        auto& p_is_slider = is_auto ? auto_pressed_primary_is_slider : pressed_primary_is_slider;
        auto& p_name = is_auto ? auto_pressed_primary_name : pressed_primary_name;
        if (p_comp) {
            const proscenia::NativeAssetObject* target = p_comp;
            const bool was_slider = p_is_slider;
            const std::string tname = std::move(p_name);
            p_comp = nullptr;
            p_is_slider = false;
            p_name.clear();
            if (obj_bridge.is_object_alive(target)) {
                err_buf[0] = '\0';
                (void)obj_bridge.invoke_pointer_handler(host, target, &err, 0x04u);
                if (!was_slider) {
                    const bool still_over =
                        up_hit.hit && !up_hit.blocked && up_hit.primary_comp == target;
                    if (still_over && obj_bridge.is_object_alive(target) &&
                        obj_bridge.is_selectable_interactable(host, target)) {
                        err_buf[0] = '\0';
                        const bool ok = obj_bridge.invoke_button_click(host, target, &err);
                        ++button_clicks;
                        std::printf("[UI] %sButton.onClick name=\"%s\" ok=%d %s\n", tag,
                                    tname.c_str(), ok ? 1 : 0, err_buf);
                    } else {
                        std::printf("[UI] %sButton.onClick cancelled name=\"%s\" still_over=%d\n",
                                    tag, tname.c_str(), still_over ? 1 : 0);
                    }
                }
            }
        }
        for (const auto* pc : comps) {
            if (!obj_bridge.is_object_alive(pc)) continue;
            const bool in_up_hit =
                up_hit.hit && !up_hit.blocked &&
                (std::find(up_hit.pointer_comps.begin(), up_hit.pointer_comps.end(), pc) !=
                 up_hit.pointer_comps.end());
            const uint32_t mask = in_up_hit ? 0x0Cu : 0x04u;
            err_buf[0] = '\0';
            const bool ok = obj_bridge.invoke_pointer_handler(host, pc, &err, mask);
            if (is_auto) {
                std::printf("[UI] auto Pointer.%s ok=%d %s\n",
                            in_up_hit ? "UpClick" : "Up(cancelled)", ok ? 1 : 0, err_buf);
            }
        }
        comps.clear();
    };

    uint32_t logged_phys_w = 0u, logged_phys_h = 0u;
    uint32_t logged_ren_w = 0u, logged_ren_h = 0u;
    bool logged_lb = false;

    // Show the window now that heavy boot initialization has completed and the event loop is
    // ready to pump events immediately. Apply any deferred fullscreen/windowed resolution mode
    // only after showing so macOS transitions cleanly.
    if (!window_shown) {
        (void)SDL_ShowWindow(window);
        window_shown = true;
        if (max_frames == 0 || start_fullscreen) {
            apply_window_mode(pending_fs_mode);
        }
        const SDL_WindowFlags init_fl = SDL_GetWindowFlags(window);
        obj_bridge.set_app_focused((init_fl & SDL_WINDOW_INPUT_FOCUS) != 0u);
    }

    while (!quit_requested && (max_frames == 0 || frame_idx < max_frames)) {
        const auto frame_t0 = std::chrono::steady_clock::now();
        int cur_pt_w = 1, cur_pt_h = 1, cur_fb_w = 1, cur_fb_h = 1;
        (void)SDL_GetWindowSize(window, &cur_pt_w, &cur_pt_h);
        (void)SDL_GetWindowSizeInPixels(window, &cur_fb_w, &cur_fb_h);
        const uint32_t cur_w = static_cast<uint32_t>(std::max(1, cur_fb_w));
        const uint32_t cur_h = static_cast<uint32_t>(std::max(1, cur_fb_h));
        const float scale_x = static_cast<float>(cur_w) / static_cast<float>(std::max(1, cur_pt_w));
        const float scale_y = static_cast<float>(cur_h) / static_cast<float>(std::max(1, cur_pt_h));

        const proscenia::AspectFitPresentation pres = proscenia::compute_aspect_fit_presentation(
            cur_w, cur_h, locked_canvas_w, locked_canvas_h, render_cfg.max_rt_dim);
        last_pres = pres;
        const uint32_t render_w = pres.render_width;
        const uint32_t render_h = pres.render_height;
        last_render_w = render_w;
        last_render_h = render_h;
        const float vw = static_cast<float>(render_w);
        const float vh = static_cast<float>(render_h);
        obj_bridge.set_screen_size(static_cast<int32_t>(render_w), static_cast<int32_t>(render_h));

        if (cur_w != logged_phys_w || cur_h != logged_phys_h || render_w != logged_ren_w ||
            render_h != logged_ren_h || pres.letterboxed != logged_lb) {
            logged_phys_w = cur_w;
            logged_phys_h = cur_h;
            logged_ren_w = render_w;
            logged_ren_h = render_h;
            logged_lb = pres.letterboxed;
            std::printf("[VIEWPORT] physical=%ux%u canvas=%ux%u render=%ux%u "
                        "present=(%.0f,%.0f,%.0f,%.0f) letterbox=%d\n",
                        cur_w, cur_h, locked_canvas_w, locked_canvas_h, render_w, render_h,
                        pres.present_rect.x, pres.present_rect.y, pres.present_rect.width,
                        pres.present_rect.height, pres.letterboxed ? 1 : 0);
        }

        auto update_pointer_top = [&](float gx, float gy_top) {
            last_canvas_mx = gx;
            last_canvas_my = gy_top;
            obj_bridge.set_pointer_pos(gx, vh - gy_top);
        };

        SDL_Event ev{};
        while (SDL_PollEvent(&ev)) {
            switch (ev.type) {
                case SDL_EVENT_QUIT:
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    quit_requested = true;
                    break;
                case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
                    obj_bridge.set_fullscreen_mode(1);
                    last_applied_fs_mode = 1;
                    break;
                case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
                    obj_bridge.set_fullscreen_mode(3);
                    last_applied_fs_mode = 3;
                    break;
                case SDL_EVENT_WINDOW_MOUSE_ENTER:
                    mouse_inside_window = true;
                    break;
                case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                    mouse_inside_window = false;
                    update_hover_state(last_canvas_mx, last_canvas_my, false);
                    break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED:
                    obj_bridge.set_app_focused(true);
                    if (static const bool trace_in = (std::getenv("PROSCENIA_TRACE_INPUT") != nullptr);
                        trace_in) {
                        std::fprintf(stderr, "[SDL-IN] f=%d FOCUS_GAINED\n", frame_idx);
                    }
                    break;
                case SDL_EVENT_WINDOW_FOCUS_LOST:
                    obj_bridge.set_app_focused(false);
                    if (static const bool trace_in = (std::getenv("PROSCENIA_TRACE_INPUT") != nullptr);
                        trace_in) {
                        std::fprintf(stderr, "[SDL-IN] f=%d FOCUS_LOST\n", frame_idx);
                    }
                    mouse_inside_window = false;
                    active_slider_comp = nullptr;
                    for (int b = 0; b < 3; ++b) {
                        obj_bridge.set_mouse_button(b, false);
                    }
                    obj_bridge.release_all_keys();
                    if (pressed_primary_comp) {
                        if (obj_bridge.is_object_alive(pressed_primary_comp)) {
                            err_buf[0] = '\0';
                            (void)obj_bridge.invoke_pointer_handler(host, pressed_primary_comp,
                                                                    &err, 0x04u);
                        }
                        pressed_primary_comp = nullptr;
                        pressed_primary_is_slider = false;
                        pressed_primary_name.clear();
                    }
                    for (const auto* pc : active_pointer_comps) {
                        if (!obj_bridge.is_object_alive(pc)) continue;
                        err_buf[0] = '\0';
                        (void)obj_bridge.invoke_pointer_handler(host, pc, &err, 0x04u);
                    }
                    active_pointer_comps.clear();
                    update_hover_state(last_canvas_mx, last_canvas_my, false);
                    break;
                case SDL_EVENT_MOUSE_MOTION: {
                    if (ev.motion.which == SDL_TOUCH_MOUSEID) break;
                    float mx = 0.0f, my_top = 0.0f;
                    const bool inside = proscenia::map_physical_to_canvas_point(
                        pres, ev.motion.x * scale_x, ev.motion.y * scale_y, mx, my_top);
                    mouse_inside_window = inside;
                    update_pointer_top(mx, my_top);
                    update_hover_state(mx, my_top, inside);
                    if ((ev.motion.state & SDL_BUTTON_LMASK) != 0u && active_slider_comp &&
                        ((active_slider_dir == 2 || active_slider_dir == 3)
                             ? (active_slider_rect.height > 1.0f)
                             : (active_slider_rect.width > 1.0f))) {
                        const float norm =
                            compute_slider_norm(active_slider_rect, active_slider_dir, mx, my_top);
                        err_buf[0] = '\0';
                        (void)obj_bridge.invoke_slider_set(host, active_slider_comp, norm, &err);
                    }
                    break;
                }
                case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                    if (ev.button.which == SDL_TOUCH_MOUSEID) break;
                    float mx = 0.0f, my_top = 0.0f;
                    const bool inside = proscenia::map_physical_to_canvas_point(
                        pres, ev.button.x * scale_x, ev.button.y * scale_y, mx, my_top);
                    static const bool trace_in = (std::getenv("PROSCENIA_TRACE_INPUT") != nullptr);
                    if (trace_in) {
                        std::fprintf(stderr,
                                     "[SDL-IN] f=%d DOWN btn=%u clicks=%u which=%u "
                                     "raw=(%.1f,%.1f) canvas=(%.1f,%.1f) inside=%d managed=%d "
                                     "splash=%d\n",
                                     frame_idx, static_cast<unsigned>(ev.button.button),
                                     static_cast<unsigned>(ev.button.clicks),
                                     static_cast<unsigned>(ev.button.which), ev.button.x,
                                     ev.button.y, mx, my_top, inside ? 1 : 0,
                                     obj_bridge.has_active_input_system_ui_module() ? 1 : 0,
                                     splash_active ? 1 : 0);
                    }
                    update_pointer_top(mx, my_top);
                    if (!inside) break;
                    if (ev.button.button == SDL_BUTTON_LEFT) {
                        if (splash_active) {
                            splash_active = false;
                        } else if (!obj_bridge.has_active_input_system_ui_module()) {
                            active_slider_comp = nullptr;
                            (void)dispatch_pointer_down(mx, my_top, false, active_pointer_comps);
                        }
                        // Public Unity contract: Input.GetMouseButtonDown(0) / KeyCode.Mouse0 fire
                        // even when a UI Graphic/raycast blocker is under the pointer.
                        obj_bridge.set_mouse_button(0, true);
                    } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                        obj_bridge.set_mouse_button(1, true);
                    } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
                        obj_bridge.set_mouse_button(2, true);
                    }
                    break;
                }
                case SDL_EVENT_MOUSE_BUTTON_UP: {
                    if (ev.button.which == SDL_TOUCH_MOUSEID) break;
                    float mx = 0.0f, my_top = 0.0f;
                    (void)proscenia::map_physical_to_canvas_point(
                        pres, ev.button.x * scale_x, ev.button.y * scale_y, mx, my_top);
                    static const bool trace_in = (std::getenv("PROSCENIA_TRACE_INPUT") != nullptr);
                    if (trace_in) {
                        std::fprintf(stderr,
                                     "[SDL-IN] f=%d UP btn=%u clicks=%u which=%u "
                                     "raw=(%.1f,%.1f) canvas=(%.1f,%.1f) managed=%d\n",
                                     frame_idx, static_cast<unsigned>(ev.button.button),
                                     static_cast<unsigned>(ev.button.clicks),
                                     static_cast<unsigned>(ev.button.which), ev.button.x,
                                     ev.button.y, mx, my_top,
                                     obj_bridge.has_active_input_system_ui_module() ? 1 : 0);
                    }
                    update_pointer_top(mx, my_top);
                    if (ev.button.button == SDL_BUTTON_LEFT) {
                        active_slider_comp = nullptr;
                        obj_bridge.set_mouse_button(0, false);
                        if (!obj_bridge.has_active_input_system_ui_module()) {
                            dispatch_pointer_up(mx, my_top, active_pointer_comps, false);
                        } else {
                            active_pointer_comps.clear();
                        }
                    } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                        obj_bridge.set_mouse_button(1, false);
                    } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
                        obj_bridge.set_mouse_button(2, false);
                    }
                    break;
                }
                case SDL_EVENT_MOUSE_WHEEL: {
                    obj_bridge.add_scroll_delta(ev.wheel.x, ev.wheel.y);
                    if (!splash_active && !obj_bridge.has_active_input_system_ui_module()) {
                        if (const auto* sr = proscenia::resolve_ui_scroll_target(
                                ui_hits, last_canvas_mx, last_canvas_my)) {
                            err_buf[0] = '\0';
                            (void)obj_bridge.invoke_pointer_handler(host, sr, &err, 0x20u);
                        }
                    }
                    break;
                }
                case SDL_EVENT_FINGER_DOWN: {
                    if (SDL_GetTouchDeviceType(ev.tfinger.touchID) != SDL_TOUCH_DEVICE_DIRECT) {
                        break;
                    }
                    float mx = 0.0f, my_top = 0.0f;
                    const bool inside = proscenia::map_physical_to_canvas_point(
                        pres, ev.tfinger.x * static_cast<float>(cur_w),
                        ev.tfinger.y * static_cast<float>(cur_h), mx, my_top);
                    update_pointer_top(mx, my_top);
                    if (!inside) break;
                    if (splash_active) {
                        splash_active = false;
                    } else if (!obj_bridge.has_active_input_system_ui_module()) {
                        active_slider_comp = nullptr;
                        (void)dispatch_pointer_down(mx, my_top, false, active_pointer_comps);
                    }
                    obj_bridge.set_mouse_button(0, true);
                    break;
                }
                case SDL_EVENT_FINGER_MOTION: {
                    if (SDL_GetTouchDeviceType(ev.tfinger.touchID) != SDL_TOUCH_DEVICE_DIRECT) {
                        break;
                    }
                    float mx = 0.0f, my_top = 0.0f;
                    (void)proscenia::map_physical_to_canvas_point(
                        pres, ev.tfinger.x * static_cast<float>(cur_w),
                        ev.tfinger.y * static_cast<float>(cur_h), mx, my_top);
                    update_pointer_top(mx, my_top);
                    if (!obj_bridge.has_active_input_system_ui_module() && active_slider_comp &&
                        ((active_slider_dir == 2 || active_slider_dir == 3)
                             ? (active_slider_rect.height > 1.0f)
                             : (active_slider_rect.width > 1.0f))) {
                        const float norm =
                            compute_slider_norm(active_slider_rect, active_slider_dir, mx, my_top);
                        err_buf[0] = '\0';
                        (void)obj_bridge.invoke_slider_set(host, active_slider_comp, norm, &err);
                    }
                    break;
                }
                case SDL_EVENT_FINGER_UP: {
                    if (SDL_GetTouchDeviceType(ev.tfinger.touchID) != SDL_TOUCH_DEVICE_DIRECT) {
                        break;
                    }
                    float mx = 0.0f, my_top = 0.0f;
                    (void)proscenia::map_physical_to_canvas_point(
                        pres, ev.tfinger.x * static_cast<float>(cur_w),
                        ev.tfinger.y * static_cast<float>(cur_h), mx, my_top);
                    update_pointer_top(mx, my_top);
                    active_slider_comp = nullptr;
                    obj_bridge.set_mouse_button(0, false);
                    if (!obj_bridge.has_active_input_system_ui_module()) {
                        dispatch_pointer_up(mx, my_top, active_pointer_comps, false);
                    } else {
                        active_pointer_comps.clear();
                    }
                    break;
                }
                case SDL_EVENT_KEY_DOWN:
                    if (!ev.key.repeat) {
                        const bool cmd_quit =
                            ((ev.key.mod & SDL_KMOD_GUI) != 0u) && (ev.key.key == SDLK_Q);
                        const bool toggle_fs =
                            (ev.key.key == SDLK_F11) ||
                            (((ev.key.mod & SDL_KMOD_ALT) != 0u) &&
                             (ev.key.key == SDLK_RETURN || ev.key.key == SDLK_KP_ENTER));
                        if (cmd_quit) {
                            quit_requested = true;
                        } else if (toggle_fs) {
                            const bool is_fs =
                                (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0u;
                            if (!is_fs) {
                                apply_window_mode(1);
                                obj_bridge.set_fullscreen_mode(1);
                            } else {
                                apply_window_mode(3);
                                obj_bridge.set_fullscreen_mode(3);
                            }
                        } else {
                            if (splash_active) splash_active = false;
                            const int kc = map_sdl_key_to_unity_keycode(ev.key.key);
                            if (kc != 0) obj_bridge.set_key(kc, true);
                        }
                    }
                    break;
                case SDL_EVENT_KEY_UP: {
                    const int kc = map_sdl_key_to_unity_keycode(ev.key.key);
                    if (kc != 0) obj_bridge.set_key(kc, false);
                    break;
                }
                default:
                    break;
            }
        }
        if (quit_requested || check_app_quit()) break;

        const auto now = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - last_frame_t).count(),
                                    1.0f / 240.0f, 0.1f);
        last_frame_t = now;
        const int64_t total_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - t0).count();

        if (splash_active) {
            splash_elapsed_ms += static_cast<double>(dt) * 1000.0;
            if (splash_elapsed_ms >= kSplashDurationMs) splash_active = false;
        }

        if (auto_release_frame >= 0 && frame_idx == auto_release_frame) {
            auto_release_frame = -1;
            update_pointer_top(auto_release_x, auto_release_y);
            update_hover_state(auto_release_x, auto_release_y, true);
            obj_bridge.set_mouse_button(0, false);
            if (!obj_bridge.has_active_input_system_ui_module()) {
                dispatch_pointer_up(auto_release_x, auto_release_y, auto_pointer_comps, true);
            } else {
                auto_pointer_comps.clear();
                ++button_clicks;
            }
        }
        if (!auto_moves.empty() && !splash_active) {
            for (const auto& [mf, nx, ny] : auto_moves) {
                if (mf != frame_idx) continue;
                const float cx = nx * vw;
                const float cy = ny * vh;
                mouse_inside_window = true;
                update_pointer_top(cx, cy);
                update_hover_state(cx, cy, true);
                std::printf("[UI] auto Move frame=%d pos=(%.1f,%.1f)\n", frame_idx, cx, cy);
            }
        }
        if (!auto_taps.empty() && !splash_active) {
            for (const auto& [tf, nx, ny] : auto_taps) {
                if (tf != frame_idx) continue;
                const float cx = nx * vw;
                const float cy = ny * vh;
                mouse_inside_window = true;
                update_pointer_top(cx, cy);
                obj_bridge.set_mouse_button(0, true);
                obj_bridge.set_mouse_button(0, false);
                std::printf("[UI] auto Tap(same-frame) frame=%d pos=(%.1f,%.1f)\n", frame_idx, cx,
                            cy);
            }
        }
        if (!auto_clicks.empty() && !splash_active) {
            for (const auto& [cf, nx, ny] : auto_clicks) {
                if (cf != frame_idx) continue;
                const float cx = nx * vw;
                const float cy = ny * vh;
                update_pointer_top(cx, cy);
                if (!obj_bridge.has_active_input_system_ui_module()) {
                    (void)dispatch_pointer_down(cx, cy, true, auto_pointer_comps);
                } else {
                    std::printf("[UI] auto ManagedClick frame=%d pos=(%.1f,%.1f)\n",
                                frame_idx, cx, cy);
                }
                obj_bridge.set_mouse_button(0, true);
                auto_release_frame = frame_idx + 2;
                auto_release_x = cx;
                auto_release_y = cy;
            }
        }
        if (!auto_holds.empty() && !splash_active) {
            for (const auto& [hf, hold_len, nx1, ny1, nx2, ny2] : auto_holds) {
                if (hf != frame_idx) continue;
                const float cx1 = nx1 * vw;
                const float cy1 = ny1 * vh;
                const float cx2 = nx2 * vw;
                const float cy2 = ny2 * vh;
                update_pointer_top(cx1, cy1);
                std::printf("[UI] auto Hold.Down frame=%d hold_frames=%d pos=(%.1f,%.1f) "
                            "release_pos=(%.1f,%.1f)\n",
                            frame_idx, hold_len, cx1, cy1, cx2, cy2);
                if (!obj_bridge.has_active_input_system_ui_module()) {
                    (void)dispatch_pointer_down(cx1, cy1, true, auto_pointer_comps);
                }
                obj_bridge.set_mouse_button(0, true);
                auto_release_frame = frame_idx + hold_len;
                auto_release_x = cx2;
                auto_release_y = cy2;
            }
        }
        if (!auto_key_holds.empty() && !splash_active) {
            for (const auto& [kf_down, kf_up, kc] : auto_key_holds) {
                if (frame_idx == kf_down) {
                    obj_bridge.set_key(kc, true);
                    std::printf("[INPUT] auto KeyDown frame=%d keycode=%d\n", frame_idx, kc);
                } else if (frame_idx == kf_up) {
                    obj_bridge.set_key(kc, false);
                    std::printf("[INPUT] auto KeyUp frame=%d keycode=%d\n", frame_idx, kc);
                }
            }
        }
        if (check_app_quit()) break;

        obj_bridge.clear_event_system_selection(host, true);
        obj_bridge.pump_native_input(host);

        const auto script_t0 = std::chrono::steady_clock::now();
        if (m_sleep != 0 && (frame_idx < 30 || (frame_idx & 15) == 0)) {
            proscenia_value_t ms_arg{};
            ms_arg.kind = PROSCENIA_VAL_I32;
            ms_arg.as.i32 = (frame_idx < 10) ? 5 : 2;
            (void)host->vtable->invoke_method(host, m_sleep, PROSCENIA_VM_HANDLE_NULL, 1u, &ms_arg,
                                              nullptr, &err);
        }

        (void)runtime.step_frame(dt);
        obj_bridge.pump_async_operations(host);
        obj_bridge.awaken_instantiated_behaviours(host);
        obj_bridge.tick_behaviour_update(host);
        obj_bridge.tick_coroutines(host, dt);
        obj_bridge.tick_video_players(host, dt);
        if (m_aw_upd != 0) {
            err_buf[0] = '\0';
            if (host->vtable->invoke_method(host, m_aw_upd, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                            nullptr, &err) != PROSCENIA_SCRIPT_OK &&
                async_pump_errs++ < 5) {
                std::printf("[AW_UPD] err=%s\n", err_buf);
            }
        }
        if (m_aw_eof != 0) {
            err_buf[0] = '\0';
            if (host->vtable->invoke_method(host, m_aw_eof, PROSCENIA_VM_HANDLE_NULL, 0u, nullptr,
                                            nullptr, &err) != PROSCENIA_SCRIPT_OK &&
                async_pump_errs++ < 5) {
                std::printf("[AW_EOF] err=%s\n", err_buf);
            }
        }
        if (m_sync_exec != 0) {
            err_buf[0] = '\0';
            if (host->vtable->invoke_method(host, m_sync_exec, PROSCENIA_VM_HANDLE_NULL, 0u,
                                            nullptr, nullptr, &err) != PROSCENIA_SCRIPT_OK &&
                async_pump_errs++ < 5) {
                std::printf("[SYNC] err=%s\n", err_buf);
            }
        }
        if (!invoke_beh_done && !invoke_beh_spec.empty() && frame_idx == 24) {
            invoke_beh_done = true;
            const auto colon = invoke_beh_spec.find(':');
            if (colon != std::string::npos) {
                const std::string tname = invoke_beh_spec.substr(0, colon);
                const std::string mname = invoke_beh_spec.substr(colon + 1);
                err_buf[0] = '\0';
                const bool ok = obj_bridge.invoke_behaviour_method(host, tname, mname, &err);
                std::printf("[INVOKE] %s.%s ok=%d %s\n", tname.c_str(), mname.c_str(), ok ? 1 : 0,
                            err_buf);
            }
        }
        if (check_app_quit()) break;

        const auto script_t1 = std::chrono::steady_clock::now();
        const auto render_t0 = script_t1;
        frame_renderer.upload_queued_textures(renderer, frame_idx);

        if (audio_ready) {
            for (const auto& [src_id, st] : active_streams) {
                (void)src_id;
                if (!st.clip) continue;
                for (int k = 0; k < 2; ++k) {
                    if (audio.stream_free_frames(st.voice_id) < 4096u) break;
                    if (!obj_bridge.invoke_audio_pcm_reader(host, *st.clip, 4096u,
                                                            stream_scratch) ||
                        stream_scratch.empty()) {
                        break;
                    }
                    audio.push_pcm_stream_f32(st.voice_id, stream_scratch);
                }
            }
            audio.update(dt);
        }

        renderer.resize(cur_w, cur_h);
        const bool need_game_rt = pres.letterboxed || render_w != cur_w || render_h != cur_h;
        if (need_game_rt) {
            if (game_rt == proscenia::kNullTextureHandle || game_rt_w != render_w ||
                game_rt_h != render_h) {
                if (game_rt != proscenia::kNullTextureHandle) {
                    renderer.destroy_texture(game_rt);
                    game_rt = proscenia::kNullTextureHandle;
                }
                if (auto rtr = renderer.create_render_target(render_w, render_h, false); rtr) {
                    game_rt = rtr.value();
                    game_rt_w = render_w;
                    game_rt_h = render_h;
                }
            }
        }

        bool capture_this_frame = false;
        for (const auto& [df, dp] : dump_frames) {
            (void)dp;
            if (df == frame_idx) {
                capture_this_frame = true;
                break;
            }
        }
        if (capture_this_frame && sdl_gpu_ptr) {
            sdl_gpu_ptr->request_frame_capture();
        }
        renderer.begin_frame(proscenia::FrameClearParams{{0.0f, 0.0f, 0.0f, 1.0f}, true, true});

        ui_hits.clear();
        bool in_game_rt = false;
        if (splash_active) {
            if (need_game_rt && game_rt != proscenia::kNullTextureHandle) {
                in_game_rt = renderer.begin_render_target(
                    game_rt, true, proscenia::Color{0.05f, 0.06f, 0.10f, 1.0f});
            }
            const double t = splash_elapsed_ms / kSplashDurationMs;
            float alpha = 1.0f;
            if (t < 0.25) alpha = static_cast<float>(t / 0.25);
            else if (t > 0.75) alpha = static_cast<float>((1.0 - t) / 0.25);
            alpha = std::clamp(alpha, 0.0f, 1.0f);

            const float title_px = std::clamp(vh * 0.075f, 28.0f, 72.0f);
            if (const auto* te = frame_renderer.get_or_create_text_tex(
                    renderer, app_info.product, title_px, static_cast<uint32_t>(vw * 0.85f),
                    static_cast<uint32_t>(vh * 0.25f), 1)) {
                const float tw = static_cast<float>(te->width);
                const float th = static_cast<float>(te->height);
                renderer.draw_quad(proscenia::QuadDrawCmd{
                    te->handle,
                    proscenia::Rect{(vw - tw) * 0.5f, vh * 0.42f - th * 0.5f, tw, th},
                    proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    proscenia::Color{0.96f, 0.97f, 1.0f, alpha},
                });
            }
            const float sub_px = std::clamp(vh * 0.032f, 14.0f, 28.0f);
            if (const auto* se = frame_renderer.get_or_create_text_tex(
                    renderer, "Powered by Proscenia", sub_px, static_cast<uint32_t>(vw * 0.6f),
                    static_cast<uint32_t>(vh * 0.12f), 1)) {
                const float sw = static_cast<float>(se->width);
                const float sh = static_cast<float>(se->height);
                renderer.draw_quad(proscenia::QuadDrawCmd{
                    se->handle,
                    proscenia::Rect{(vw - sw) * 0.5f, vh * 0.54f - sh * 0.5f, sw, sh},
                    proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                    proscenia::Color{0.62f, 0.72f, 0.92f, alpha * 0.9f},
                });
            }
        } else {
            proscenia::PlayerFrameDiag frame_diag{};
            frame_diag.diag_ui = diag_ui;
            for (const auto& [df, dname] : diag_go_targets) {
                if (frame_idx == df) {
                    frame_diag.dump_diag_go = true;
                    frame_diag.diag_go_name = dname;
                    break;
                }
            }
            const auto fstats = frame_renderer.render_frame(
                renderer, host, vw, vh, render_w, render_h, frame_idx, total_ms, ui_hits,
                frame_diag, [&]() {
                    if (need_game_rt && game_rt != proscenia::kNullTextureHandle) {
                        in_game_rt = renderer.begin_render_target(
                            game_rt, true, proscenia::Color{0.0f, 0.0f, 0.0f, 1.0f});
                    }
                });
            if (fstats.ui_quads != last_ui_quads || fstats.ui_texts != last_ui_texts ||
                fstats.ui_buttons != last_buttons || fstats.ui_nine_slices != last_nine_slices) {
                last_ui_quads = fstats.ui_quads;
                last_ui_texts = fstats.ui_texts;
                last_buttons = fstats.ui_buttons;
                last_nine_slices = fstats.ui_nine_slices;
                std::printf("[UI] quads=%zu nine_slices=%zu texts=%zu buttons=%zu "
                            "canvases=%zu frame=%d\n",
                            last_ui_quads, last_nine_slices, last_ui_texts, last_buttons,
                            fstats.canvases, frame_idx);
            }
        }
        if (in_game_rt) {
            renderer.end_render_target();
            renderer.draw_quad(proscenia::QuadDrawCmd{
                game_rt, pres.present_rect, proscenia::Rect{0.0f, 0.0f, 1.0f, 1.0f},
                proscenia::Color{1.0f, 1.0f, 1.0f, 1.0f}});
        }

        const auto present_t0 = std::chrono::steady_clock::now();
        renderer.end_frame();
        const auto render_t1 = std::chrono::steady_clock::now();
        if (capture_this_frame) {
            auto px_r = renderer.readback_rgba8();
            for (const auto& [df, dp] : dump_frames) {
                if (df != frame_idx) continue;
                if (px_r) {
                    const bool ok =
                        proscenia::save_rgba8_png_file(dp, cur_w, cur_h, px_r.value());
                    std::printf("[DUMP] frame=%d %ux%u -> %s (ok=%d)\n", frame_idx, cur_w, cur_h,
                                dp.c_str(), ok ? 1 : 0);
                } else {
                    std::printf("[DUMP] frame=%d readback failed: %s\n", frame_idx,
                                px_r.error().message.c_str());
                }
            }
        }

        obj_bridge.end_input_frame();
        // Re-evaluate hover state against the freshly rebuilt ui_hits every frame so UI layout
        // changes, modals opening/closing, or hidden/disabled targets under a stationary cursor
        // immediately fire OnPointerExit / OnPointerEnter.
        update_hover_state(last_canvas_mx, last_canvas_my, mouse_inside_window);
        if (check_app_quit()) break;
        if (perf_phases) {
            const auto frame_t1 = std::chrono::steady_clock::now();
            frame_perf.push_back(FramePerfSample{
                std::chrono::duration<double, std::milli>(frame_t1 - frame_t0).count(),
                std::chrono::duration<double, std::milli>(script_t1 - script_t0).count(),
                std::chrono::duration<double, std::milli>(present_t0 - render_t0).count(),
                std::chrono::duration<double, std::milli>(render_t1 - present_t0).count(),
            });
        }
        if (mem_stats && (frame_idx == 600 || frame_idx == 1125 || frame_idx == 1250)) {
            std::printf("=== [MEM-STATS] frame=%d ===\n", frame_idx);
            assets.dump_memory_stats();
            obj_bridge.dump_memory_stats();
            frame_renderer.dump_memory_stats();
            if (sdl_gpu_ptr) sdl_gpu_ptr->dump_memory_stats();
            std::fflush(stdout);
        }
        ++frame_idx;
    }

    if (mem_stats) {
        std::printf("=== [MEM-STATS] exit frame=%d ===\n", frame_idx);
        assets.dump_memory_stats();
        obj_bridge.dump_memory_stats();
        frame_renderer.dump_memory_stats();
        if (sdl_gpu_ptr) sdl_gpu_ptr->dump_memory_stats();
        std::fflush(stdout);
    }

    obj_bridge.invoke_application_quit(host);

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    proscenia_script_stats_t stats{};
    (void)host->vtable->get_stats(host, &stats);
    uint64_t drawables = static_cast<uint64_t>(frame_idx);
    if (sdl_gpu_ptr) {
        drawables = sdl_gpu_ptr->presented_frames();
    }
    std::printf("player_summary backend=sdl3 renderer=%s product=\"%s\" init_invoked=%zu frames=%d "
                "drawables=%llu ui_quads=%zu ui_texts=%zu buttons=%zu clicks=%llu "
                "tex_bound=%llu tex_uploaded=%llu active_bg=\"%s\" "
                "audio_plays=%llu audio_voices=%llu assemblies=%llu "
                "method_invokes=%llu icall_invokes=%llu elapsed_ms=%lld\n",
                std::string(renderer.name()).c_str(), app_info.product.c_str(), init_invoked_total,
                frame_idx, static_cast<unsigned long long>(drawables), last_ui_quads, last_ui_texts,
                last_buttons, static_cast<unsigned long long>(button_clicks),
                static_cast<unsigned long long>(tex_bound_events),
                static_cast<unsigned long long>(frame_renderer.tex_uploaded_count()),
                frame_renderer.active_bg_key().c_str(),
                static_cast<unsigned long long>(audio_play_events),
                static_cast<unsigned long long>(audio_voices_started),
                static_cast<unsigned long long>(stats.loaded_assemblies),
                static_cast<unsigned long long>(stats.method_invokes),
                static_cast<unsigned long long>(stats.icall_invokes),
                static_cast<long long>(elapsed_ms));

    if (perf_phases && !frame_perf.empty()) {
        std::printf("perf_boot ms=%.2f\n", boot_init_ms);
        auto report_phase = [&](const char* name, size_t start, size_t end_excl) {
            const size_t n_total = frame_perf.size();
            if (start >= n_total) return;
            const size_t hi = std::min(end_excl, n_total);
            if (hi <= start) return;
            const size_t cnt = hi - start;
            std::vector<double> tot(cnt), scr(cnt), rnd(cnt), cpu_tot(cnt);
            double tot_sum = 0.0, cpu_sum = 0.0;
            for (size_t i = 0; i < cnt; ++i) {
                const auto& s = frame_perf[start + i];
                tot[i] = s.total_ms;
                scr[i] = s.script_ms;
                rnd[i] = s.render_ms;
                cpu_tot[i] = s.script_ms + s.render_ms;
                tot_sum += s.total_ms;
                cpu_sum += cpu_tot[i];
            }
            std::sort(tot.begin(), tot.end());
            std::sort(scr.begin(), scr.end());
            std::sort(rnd.begin(), rnd.end());
            std::sort(cpu_tot.begin(), cpu_tot.end());
            auto pct = [](const std::vector<double>& v, double p) -> double {
                if (v.empty()) return 0.0;
                const size_t idx = std::min(
                    v.size() - 1u,
                    static_cast<size_t>(std::floor(p * static_cast<double>(v.size() - 1u))));
                return v[idx];
            };
            const double p50 = pct(tot, 0.50);
            const double p90 = pct(tot, 0.90);
            const double p95 = pct(tot, 0.95);
            const double mx = tot.back();
            const double mean = tot_sum / static_cast<double>(cnt);
            const double cpu_p50 = pct(cpu_tot, 0.50);
            const double cpu_p95 = pct(cpu_tot, 0.95);
            const double cpu_mean = cpu_sum / static_cast<double>(cnt);
            const double fps_p50 = (p50 > 1e-6) ? (1000.0 / p50) : 0.0;
            const double fps_cpu_p50 = (cpu_p50 > 1e-6) ? (1000.0 / cpu_p50) : 0.0;
            std::printf("perf_phase name=%s frames=%zu..%zu count=%zu "
                        "wall_p50=%.2f wall_p90=%.2f wall_p95=%.2f wall_max=%.2f wall_mean=%.2f "
                        "fps_wall=%.1f cpu_p50=%.2f cpu_p95=%.2f cpu_mean=%.2f fps_cpu=%.1f "
                        "script_p50=%.2f script_p95=%.2f script_max=%.2f render_p50=%.2f\n",
                        name, start, hi - 1u, cnt, p50, p90, p95, mx, mean, fps_p50, cpu_p50,
                        cpu_p95, cpu_mean, fps_cpu_p50, pct(scr, 0.50), pct(scr, 0.95),
                        scr.back(), pct(rnd, 0.50));
        };
        report_phase("all", 0u, frame_perf.size());
        report_phase("boot_splash", 0u, 200u);
        report_phase("loading", 200u, 600u);
        report_phase("title_transition", 600u, 850u);
        report_phase("title_steady", 850u, 1000u);
        report_phase("act1_transition", 1000u, 1350u);
        report_phase("act1_steady", 1350u, 1550u);
        if (frame_perf.size() > 1550u) {
            report_phase("act1_deep", 1550u, frame_perf.size());
        }
        std::vector<size_t> idx(frame_perf.size());
        for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
        const size_t top_k = std::min<size_t>(10u, idx.size());
        std::partial_sort(idx.begin(), idx.begin() + static_cast<ptrdiff_t>(top_k), idx.end(),
                          [&](size_t a, size_t b) {
                              return frame_perf[a].total_ms > frame_perf[b].total_ms;
                          });
        std::printf("perf_top_spikes");
        for (size_t i = 0; i < top_k; ++i) {
            const size_t fi = idx[i];
            const auto& s = frame_perf[fi];
            std::printf(" f%zu=%.1fms(s=%.1f,r=%.1f)", fi, s.total_ms, s.script_ms, s.render_ms);
        }
        std::printf("\n");
    }

    obj_bridge.set_audio_backend(nullptr);
    obj_bridge.set_camera_render_callback(nullptr);
    obj_bridge.set_texture_destroyed_callback(nullptr);
    obj_bridge.set_bundle_unloaded_callback(nullptr);
    frame_renderer.destroy_gpu_resources(renderer);
    renderer.shutdown();
    renderer_owner.reset();
    SDL_DestroyWindow(window);
    if (audio_ready) {
        audio.stop_all();
        audio.shutdown();
    }
    SDL_Quit();
    obj_bridge.release_all(host);
    runtime.shutdown();
    host->vtable->destroy(host);
    return app_quit_triggered ? app_exit_code : ((drawables > 0) ? 0 : 1);
}
