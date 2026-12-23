#include "proscenia/engine/unity_object_bridge.hpp"

#include "bridge/bridge_internal.hpp"

#include <filesystem>

namespace proscenia {

using namespace bridge_detail;

Result<void> UnityObjectBridge::register_icalls(proscenia_script_host_t* host,
                                                AssetDatabase* assets,
                                                proscenia_vm_assembly_t core_module_assembly) {
    if (!host || !host->vtable || !host->vtable->register_icall || !assets) {
        return Result<void>::fail(ErrorCode::InvalidArgument,
                                  "Invalid arguments to UnityObjectBridge::register_icalls");
    }
    assets_ = assets;
    core_module_ = core_module_assembly;

    data_path_utf16_ = utf8_to_utf16_basic(assets_->data_dir());
    streaming_assets_path_utf16_ =
        utf8_to_utf16_basic(assets_->data_dir() + "/StreamingAssets");
    std::error_code ec;
    std::string persistent_dir = persistent_dir_override_;
    std::string cache_dir = cache_dir_override_;
    if (persistent_dir.empty() || cache_dir.empty()) {
        std::error_code tmp_ec;
        const std::filesystem::path sys_tmp = std::filesystem::temp_directory_path(tmp_ec);
        const std::string tmp_base =
            (!tmp_ec && !sys_tmp.empty())
                ? (sys_tmp / "proscenia_runtime").string()
                : (assets_->data_dir() + "/.proscenia_runtime");
        if (persistent_dir.empty()) persistent_dir = tmp_base + "/persistent";
        if (cache_dir.empty()) cache_dir = tmp_base + "/cache";
    }
    std::filesystem::create_directories(persistent_dir + "/Saves", ec);
    std::filesystem::create_directories(cache_dir, ec);
    persistent_data_path_utf16_ = utf8_to_utf16_basic(persistent_dir);
    temp_cache_path_utf16_ = utf8_to_utf16_basic(cache_dir);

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
    bindings.entries.reserve(1500);
    append_icalls_core(bindings);
    append_icalls_graphics(bindings);
    append_icalls_ui(bindings);
    append_icalls_media(bindings);
    append_icalls_assets(bindings);
    for (const auto& b : bindings.entries) {
        if (host->vtable->register_icall(host, b.sig, b.fn, this) != PROSCENIA_SCRIPT_OK) {
            return Result<void>::fail(ErrorCode::ScriptError,
                                      std::string("Failed to register icall: ") + b.sig);
        }
    }
    return Result<void>::ok();
}

} // namespace proscenia
