#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge/bridge_internal.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace proscenia {

using namespace bridge_detail;

namespace {

std::string normalize_unity_path(std::string path) {
    for (char& ch : path) {
        if (ch == '\\') ch = '/';
    }
    while (path.size() > 1u && path.back() == '/') {
        // Keep drive roots such as "C:/".
        if (path.size() == 3u && path[1] == ':') break;
        path.pop_back();
    }
    return path;
}

std::string sanitize_path_component(std::string_view raw, std::string_view fallback) {
    std::string out;
    out.reserve(raw.size());
    for (char ch : raw) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20u || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') {
            out.push_back('_');
        } else {
            out.push_back(ch);
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    if (out.empty() || out == "." || out == "..") return std::string(fallback);
    return out;
}

#if !defined(__ANDROID__)
std::string get_env_str(const char* name) {
    const char* val = std::getenv(name);
    return (val && val[0] != '\0') ? std::string(val) : std::string{};
}
#endif

void populate_identity_from_app_info(const std::string& data_dir, std::string& company,
                                     std::string& product) {
    if (!company.empty() && !product.empty()) return;
    std::ifstream in(std::filesystem::path(data_dir) / "app.info");
    std::string line1, line2;
    if (in.is_open()) {
        if (std::getline(in, line1)) {
            while (!line1.empty() && (line1.back() == '\r' || line1.back() == '\n')) line1.pop_back();
            if (company.empty() && !line1.empty()) company = line1;
        }
        if (std::getline(in, line2)) {
            while (!line2.empty() && (line2.back() == '\r' || line2.back() == '\n')) line2.pop_back();
            if (product.empty() && !line2.empty()) product = line2;
        }
    }
    if (company.empty()) company = "Proscenia";
    if (product.empty()) {
        const std::filesystem::path dp(data_dir);
        std::string name = dp.filename().string();
        if (name.size() > 5u && name.substr(name.size() - 5u) == "_Data") {
            name.resize(name.size() - 5u);
        } else if (name == "Data" && dp.has_parent_path()) {
            name = dp.parent_path().filename().string();
        }
        product = (!name.empty() && name != "." && name != "..") ? name : "App";
    }
}

} // namespace

UnityObjectBridge::DefaultStoragePaths UnityObjectBridge::resolve_default_storage_paths(
    std::string_view company_utf8, std::string_view product_utf8,
    std::string_view data_dir_utf8) {
    const std::string company = sanitize_path_component(company_utf8, "Proscenia");
    const std::string product = sanitize_path_component(product_utf8, "App");

    std::error_code tmp_ec;
    const std::filesystem::path sys_tmp = std::filesystem::temp_directory_path(tmp_ec);
    const std::filesystem::path fallback_base =
        (!tmp_ec && !sys_tmp.empty())
            ? (sys_tmp / "proscenia_runtime" / company / product)
            : (std::filesystem::path(data_dir_utf8) / ".proscenia_runtime");

    std::filesystem::path persistent;
    std::filesystem::path cache;
    std::filesystem::path log_file;

#if defined(__ANDROID__)
    // Android hosts should pass app-private filesDir/cacheDir via set_storage_dirs().
    persistent = fallback_base / "persistent";
    cache = fallback_base / "cache";
    log_file = persistent / "Player.log";
#elif defined(__APPLE__) && TARGET_OS_IPHONE
    const std::string home = get_env_str("HOME");
    if (!home.empty()) {
        persistent = std::filesystem::path(home) / "Documents";
        cache = std::filesystem::path(home) / "Library" / "Caches";
        log_file = persistent / "Player.log";
    } else {
        persistent = fallback_base / "persistent";
        cache = fallback_base / "cache";
        log_file = persistent / "Player.log";
    }
#elif defined(__APPLE__)
    const std::string home = get_env_str("HOME");
    if (!home.empty()) {
        // Matches public Unity Application.{persistentDataPath,temporaryCachePath,consoleLogPath}
        // conventions on macOS: ~/Library/{Application Support,Caches,Logs}/<company>/<product>.
        persistent =
            std::filesystem::path(home) / "Library" / "Application Support" / company / product;
        cache = std::filesystem::path(home) / "Library" / "Caches" / company / product;
        log_file = std::filesystem::path(home) / "Library" / "Logs" / company / product /
                   "Player.log";
    } else {
        persistent = fallback_base / "persistent";
        cache = fallback_base / "cache";
        log_file = persistent / "Player.log";
    }
#elif defined(_WIN32)
    const std::string userprofile = get_env_str("USERPROFILE");
    const std::string localappdata = get_env_str("LOCALAPPDATA");
    if (!userprofile.empty()) {
        persistent =
            std::filesystem::path(userprofile) / "AppData" / "LocalLow" / company / product;
    } else {
        const std::string appdata = get_env_str("APPDATA");
        persistent = !appdata.empty() ? (std::filesystem::path(appdata) / company / product)
                                      : (fallback_base / "persistent");
    }
    cache = !localappdata.empty()
                ? (std::filesystem::path(localappdata) / "Temp" / company / product)
                : (fallback_base / "cache");
    log_file = persistent / "Player.log";
#else
    const std::string xdg_cfg = get_env_str("XDG_CONFIG_HOME");
    const std::string xdg_cache = get_env_str("XDG_CACHE_HOME");
    const std::string home = get_env_str("HOME");
    if (!xdg_cfg.empty()) {
        persistent = std::filesystem::path(xdg_cfg) / "unity3d" / company / product;
    } else if (!home.empty()) {
        persistent = std::filesystem::path(home) / ".config" / "unity3d" / company / product;
    } else {
        persistent = fallback_base / "persistent";
    }
    if (!xdg_cache.empty()) {
        cache = std::filesystem::path(xdg_cache) / company / product;
    } else if (!home.empty()) {
        cache = std::filesystem::path(home) / ".cache" / company / product;
    } else {
        cache = fallback_base / "cache";
    }
    log_file = persistent / "Player.log";
#endif

    return DefaultStoragePaths{
        normalize_unity_path(persistent.string()),
        normalize_unity_path(cache.string()),
        normalize_unity_path(log_file.string()),
    };
}

Result<void> UnityObjectBridge::register_icalls(proscenia_script_host_t* host,
                                                AssetDatabase* assets,
                                                proscenia_vm_assembly_t core_module_assembly) {
    if (!host || !host->vtable || !host->vtable->register_icall || !assets) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Invalid arguments to UnityObjectBridge::register_icalls");
    }
    assets_ = assets;
    core_module_ = core_module_assembly;

    populate_identity_from_app_info(assets_->data_dir(), app_company_utf8_, app_product_utf8_);
    if (app_version_utf8_.empty()) {
        // Read CFBundleShortVersionString from macOS .app Info.plist when available;
        // otherwise default to semantic version "1.0.0" so version parsers never hit empty string.
        const std::filesystem::path plist =
            std::filesystem::path(assets_->data_dir()).parent_path().parent_path() / "Info.plist";
        std::ifstream pin(plist);
        if (pin.is_open()) {
            std::string line;
            bool next_str = false;
            while (std::getline(pin, line)) {
                if (line.find("<key>CFBundleShortVersionString</key>") != std::string::npos) {
                    next_str = true;
                } else if (next_str) {
                    const auto s0 = line.find("<string>");
                    const auto s1 = line.find("</string>");
                    if (s0 != std::string::npos && s1 != std::string::npos && s1 > s0 + 8u) {
                        app_version_utf8_ = line.substr(s0 + 8u, s1 - (s0 + 8u));
                    }
                    break;
                }
            }
        }
        if (app_version_utf8_.empty()) {
            app_version_utf8_ = "1.0.0";
        }
    }
    app_company_utf16_ = utf8_to_utf16_basic(app_company_utf8_);
    app_product_utf16_ = utf8_to_utf16_basic(app_product_utf8_);
    app_version_utf16_ = utf8_to_utf16_basic(app_version_utf8_);

    data_path_utf8_ = normalize_unity_path(assets_->data_dir());
    streaming_assets_path_utf8_ = normalize_unity_path(assets_->data_dir() + "/StreamingAssets");
    data_path_utf16_ = utf8_to_utf16_basic(data_path_utf8_);
    streaming_assets_path_utf16_ = utf8_to_utf16_basic(streaming_assets_path_utf8_);

    std::string persistent_dir = persistent_dir_override_;
    std::string cache_dir = cache_dir_override_;
    std::string log_path = log_path_override_;
    if (persistent_dir.empty() || cache_dir.empty() || log_path.empty()) {
        const auto defaults =
            resolve_default_storage_paths(app_company_utf8_, app_product_utf8_, data_path_utf8_);
        if (persistent_dir.empty()) persistent_dir = defaults.persistent_dir;
        if (cache_dir.empty()) cache_dir = defaults.cache_dir;
        if (log_path.empty()) log_path = defaults.console_log_path;
    }
    persistent_data_path_utf8_ = normalize_unity_path(std::move(persistent_dir));
    temp_cache_path_utf8_ = normalize_unity_path(std::move(cache_dir));
    console_log_path_utf8_ = normalize_unity_path(std::move(log_path));

    std::error_code ec;
    std::filesystem::create_directories(persistent_data_path_utf8_, ec);
    std::filesystem::create_directories(temp_cache_path_utf8_, ec);
    const std::filesystem::path log_parent =
        std::filesystem::path(console_log_path_utf8_).parent_path();
    if (!log_parent.empty()) {
        std::filesystem::create_directories(log_parent, ec);
    }
    persistent_data_path_utf16_ = utf8_to_utf16_basic(persistent_data_path_utf8_);
    temp_cache_path_utf16_ = utf8_to_utf16_basic(temp_cache_path_utf8_);
    console_log_path_utf16_ = utf8_to_utf16_basic(console_log_path_utf8_);

    if (core_module_ != PROSCENIA_VM_HANDLE_NULL && host->vtable->find_class) {
        assemblies_.emplace("UnityEngine.CoreModule", core_module_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "TextAsset",
                                       &cls_text_asset_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "GameObject",
                                       &cls_game_object_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Transform",
                                       &cls_transform_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "RectTransform",
                                       &cls_rect_transform_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Component",
                                       &cls_component_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Camera", &cls_camera_);
        cls_canvas_ = resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "Canvas");
        cls_canvas_group_ =
            resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "CanvasGroup");
        cls_canvas_renderer_ =
            resolve_class(host, "UnityEngine.UIModule", "UnityEngine", "CanvasRenderer");
        cls_audio_mixer_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine.Audio", "AudioMixer");
        cls_audio_mixer_group_ = resolve_class(host, "UnityEngine.AudioModule",
                                               "UnityEngine.Audio", "AudioMixerGroup");
        cls_audio_clip_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine", "AudioClip");
        cls_audio_source_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine", "AudioSource");
        cls_audio_listener_ =
            resolve_class(host, "UnityEngine.AudioModule", "UnityEngine", "AudioListener");
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Texture2D",
                                       &cls_texture2d_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Sprite", &cls_sprite_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "SpriteRenderer",
                                       &cls_sprite_renderer_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "SpriteMask",
                                       &cls_sprite_mask_);
        if (cls_sprite_mask_ == PROSCENIA_VM_HANDLE_NULL) {
            cls_sprite_mask_ =
                resolve_class(host, "UnityEngine.SpriteMaskModule", "UnityEngine", "SpriteMask");
        }
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Mesh", &cls_mesh_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "MeshFilter",
                                       &cls_mesh_filter_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "MeshRenderer",
                                       &cls_mesh_renderer_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Material",
                                       &cls_material_);
        (void)host->vtable->find_class(host, core_module_, "UnityEngine", "Shader",
                                       &cls_shader_);
        cls_font_ = resolve_class(host, "UnityEngine.TextRenderingModule", "UnityEngine", "Font");
        cls_animation_curve_ =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "AnimationCurve");
        cls_gradient_ =
            resolve_class(host, "UnityEngine.CoreModule", "UnityEngine", "Gradient");
        cls_player_loop_internal_ = resolve_class(host, "UnityEngine.CoreModule",
                                                  "UnityEngine.LowLevel",
                                                  "PlayerLoopSystemInternal");
        cls_animator_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "Animator");
        cls_runtime_anim_ctrl_ = resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine",
                                               "RuntimeAnimatorController");
        cls_animation_clip_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "AnimationClip");
        cls_animation_event_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "AnimationEvent");
        cls_anim_clip_info_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "AnimatorClipInfo");
        cls_anim_state_info_ =
            resolve_class(host, "UnityEngine.AnimationModule", "UnityEngine", "AnimatorStateInfo");
    }


    IcallBindingList bindings;
    bindings.entries.reserve(2200);
    append_icalls_core(bindings);
    append_icalls_graphics(bindings);
    append_icalls_ui(bindings);
    append_icalls_media(bindings);
    append_icalls_assets(bindings);
    append_icalls_2d_core(bindings);
    append_icalls_2d_vfx(bindings);
    for (const auto& b : bindings.entries) {
        if (host->vtable->register_icall(host, b.sig, b.fn, this) != PROSCENIA_SCRIPT_OK) {
            return Result<void>::fail(ErrorCode::ScriptError,
                                      std::string("Failed to register icall: ") + b.sig);
        }
    }
    return Result<void>::ok();
}

void UnityObjectBridge::dump_memory_stats() const {
    size_t rgba_bytes = 0u, rgba_cnt = 0u, text_bytes = 0u, mesh_bytes = 0u;
    size_t destroyed_cnt = 0u, dh_bytes = 0u, wr_bytes = 0u;
    for (const auto& up : objects_) {
        if (!up) continue;
        if (up->destroyed) ++destroyed_cnt;
        if (!up->runtime_rgba.empty()) {
            rgba_bytes += up->runtime_rgba.size();
            ++rgba_cnt;
        }
        text_bytes += up->text_bytes.size();
    }
    for (const auto& [k, md] : meshes_) {
        (void)k;
        mesh_bytes += md.positions.size() * sizeof(Vec3) + md.uvs.size() * sizeof(Vec2) +
                      md.colors.size() * sizeof(Color) + md.indices.size() * sizeof(uint32_t);
    }
    for (const auto& dh : download_handlers_) {
        if (dh) dh_bytes += dh->bytes.size();
    }
    for (const auto& wr : web_requests_) {
        if (wr) wr_bytes += wr->body.size();
    }
    std::printf("[MEM-BRIDGE] objs=%zu(destroyed=%zu, sizeof=%zu, est=%.2fMB) runtime_rgba=%zu(%.2fMB) "
                "text=%.2fMB meshes=%zu(%.2fMB) bundles=%zu temp_rt_pool=%zu "
                "dh=%zu(%.2fMB) wr=%zu(%.2fMB)\n",
                objects_.size(), destroyed_cnt, sizeof(NativeAssetObject),
                static_cast<double>(objects_.size() * sizeof(NativeAssetObject)) / (1024.0 * 1024.0),
                rgba_cnt,
                static_cast<double>(rgba_bytes) / (1024.0 * 1024.0),
                static_cast<double>(text_bytes) / (1024.0 * 1024.0), meshes_.size(),
                static_cast<double>(mesh_bytes) / (1024.0 * 1024.0), asset_bundles_.size(),
                temp_rt_pool_.size(), download_handlers_.size(),
                static_cast<double>(dh_bytes) / (1024.0 * 1024.0), web_requests_.size(),
                static_cast<double>(wr_bytes) / (1024.0 * 1024.0));
}

} // namespace proscenia
