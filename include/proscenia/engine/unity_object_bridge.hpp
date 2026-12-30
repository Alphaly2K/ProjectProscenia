#pragma once

#include "proscenia/assets/asset_database.hpp"
#include "proscenia/core/math.hpp"
#include "proscenia/core/result.hpp"
#include "proscenia/engine/ui_layout.hpp"
#include "proscenia/script_abi/proscenia_script_host.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace proscenia {

class AudioBackend;
class VideoDecoder;

// Stable native header pointed to by UnityEngine.Object.m_CachedPtr.
// Offset 8 holds int32_t instance_id so managed unsafe pointer reads match
// GetOffsetOfInstanceIDInCPlusPlusObject() == 8.
struct NativeAssetObject {
    uint64_t magic = 0x554E495441534F42ULL; // "PROSCENIAOB"
    int32_t instance_id = 0;
    int32_t class_id = 0;
    std::string name_utf8;
    std::u16string name_utf16;
    std::vector<uint8_t> text_bytes;
    proscenia_vm_gc_handle_t gc_handle = PROSCENIA_VM_HANDLE_NULL;

    // Asset identity & minimal scene/component graph metadata.
    std::string file_key;
    int64_t path_id = 0;
    bool active_self = true;
    bool enabled = true;
    uint32_t layer = 0;
    uint16_t tag = 0;
    std::string tag_name = "Untagged";
    std::u16string tag_name_utf16 = u"Untagged";
    Vec3 local_position = Vec3::zero();
    Quat local_rotation = Quat::identity();
    Vec3 local_scale = Vec3::one();
    NativeAssetObject* owner_go = nullptr;
    NativeAssetObject* transform = nullptr;
    NativeAssetObject* parent = nullptr;
    std::vector<NativeAssetObject*> children;
    std::vector<NativeAssetObject*> components;
    std::string script_full_name;
    int32_t rt_width = 0;
    int32_t rt_height = 0;
    int32_t rt_graphics_format = 0;
    int32_t rt_depth_format = 0;
    int32_t rt_mip_count = 1;
    std::vector<uint8_t> runtime_rgba;
    uint32_t runtime_tex_gen = 0;
    bool runtime_rgba_bottom_up = false;
    bool runtime_rgb24 = false;
    float cam_depth = 0.0f;
    float cam_fov = 60.0f;
    float cam_ortho_size = 5.0f;
    float cam_near = 0.3f;
    float cam_far = 1000.0f;
    int32_t cam_culling_mask = -1;
    int32_t cam_clear_flags = 1;
    int32_t cam_type = 1; // UnityEngine.CameraType: 1=Game, 2=SceneView, 4=Preview, 8=VR, 16=Reflection
    bool cam_ortho = false;
    Rect cam_rect{0.0f, 0.0f, 1.0f, 1.0f};
    Vec2 cam_lens_shift{0.0f, 0.0f};
    Color cam_bg_color{0.192f, 0.302f, 0.475f, 0.0f};
    NativeAssetObject* cam_target_texture = nullptr;
    float audio_length = 0.0f;
    int32_t audio_channels = 0;
    int32_t audio_frequency = 0;
    int32_t audio_samples = 0;
    std::string audio_source_file_key;
    std::string audio_resource_source;
    uint64_t audio_resource_offset = 0;
    uint64_t audio_resource_size = 0;
    NativeAssetObject* bound_clip = nullptr;
    bool audio_loop = false;
    float audio_volume = 1.0f;
    float audio_pitch = 1.0f;
    float audio_time = 0.0f;
    bool audio_playing = false;
    bool audio_paused = false;
    bool audio_mute = false;
    bool audio_is_stream = false;
    NativeAssetObject* audio_output_mixer_group = nullptr;
    NativeAssetObject* audio_mixer_owner = nullptr;
    NativeAssetObject* audio_mixer_parent_group = nullptr;
    int32_t audio_mixer_group_index = -1;
    std::array<uint8_t, 16> audio_mixer_group_guid{};
    bool audio_mixer_group_has_guid = false;
    mutable proscenia_vm_gc_handle_t audio_pcm_buf_gc = PROSCENIA_VM_HANDLE_NULL;
    mutable uint32_t audio_pcm_buf_len = 0;
    bool vp_prepared = false;
    bool vp_playing = false;
    bool vp_paused = false;
    bool vp_loop = false;
    bool vp_play_on_awake = false;
    bool vp_wait_for_first_frame = true;
    bool vp_skip_on_drop = true;
    bool vp_send_frame_ready_events = false;
    bool vp_direct_mute = false;
    bool vp_audio_track_enabled = true;
    bool vp_has_real_decoder = false;
    bool vp_awoke_auto_play = false;
    int32_t vp_render_mode = 1;      // 0=CameraFarPlane, 1=CameraNearPlane, 2=RenderTexture, 3=MaterialOverride, 4=APIOnly
    int32_t vp_aspect_ratio = 2;     // 0=NoScaling, 1=FitVertically, 2=FitHorizontally, 3=FitInside, 4=FitOutside, 5=Stretch
    int32_t vp_data_source = 0;      // 0=VideoClip, 1=Url
    int32_t vp_audio_output_mode = 2; // 0=None, 1=AudioSource, 2=Direct, 3=APIOnly
    float vp_playback_speed = 1.0f;
    float vp_target_camera_alpha = 1.0f;
    float vp_direct_volume = 1.0f;
    double vp_time = 0.0;
    double vp_length = 0.0;
    int64_t vp_frame = -1;
    uint64_t vp_frame_count = 0;
    float vp_frame_rate = 0.0f;
    uint32_t vp_width = 0;
    uint32_t vp_height = 0;
    uint16_t vp_audio_track_count = 0;
    uint16_t vp_controlled_audio_track_count = 1;
    uint32_t vp_generation = 0;
    std::string vp_url;
    std::u16string vp_url_utf16;
    std::string vp_target_material_property = "_MainTex";
    std::u16string vp_target_material_property_utf16 = u"_MainTex";
    NativeAssetObject* vp_clip = nullptr;
    NativeAssetObject* vp_target_texture = nullptr;
    NativeAssetObject* vp_internal_texture = nullptr;
    NativeAssetObject* vp_target_camera = nullptr;
    NativeAssetObject* vp_target_material_renderer = nullptr;
    NativeAssetObject* vp_target_audio_source = nullptr;

    // VideoClip metadata (class_id == 329).
    std::string vc_original_path;
    std::u16string vc_original_path_utf16;
    std::string vc_source_file_key;
    std::string vc_resource_source;
    uint64_t vc_resource_offset = 0;
    uint64_t vc_resource_size = 0;
    uint32_t vc_width = 0;
    uint32_t vc_height = 0;
    uint32_t vc_pixel_aspect_num = 1;
    uint32_t vc_pixel_aspect_den = 1;
    double vc_frame_rate = 0.0;
    uint64_t vc_frame_count = 0;
    bool vc_srgb = true;
    std::vector<uint16_t> vc_audio_channels;
    std::vector<uint32_t> vc_audio_sample_rates;

    // Light state (class_id == 108).
    Color light_color{1.0f, 1.0f, 1.0f, 1.0f};
    float light_intensity = 1.0f;
    float light_range = 10.0f;
    int32_t light_type = 2; // 0=Spot, 1=Directional, 2=Point
    float light_spot_angle = 30.0f;
    float light_inner_spot_angle = 21.80208f;
    float light_color_temp = 6570.0f;
    bool light_use_color_temp = false;
    int32_t light_shadows = 0;
    float light_shadow_strength = 1.0f;
    int32_t light_culling_mask = -1;
    uint32_t light_rendering_layer_mask = 1u;
    float light_cookie_size = 10.0f;
    float light_bounce_intensity = 1.0f;
    bool light_use_bounding_sphere_override = false;
    Vec4 light_bounding_sphere_override{0.0f, 0.0f, 0.0f, 0.0f};
    NativeAssetObject* light_cookie = nullptr;

    // PlayableDirector / PlayableGraph state (class_id == 320).
    int32_t pd_state = 0; // PlayState: 0=Paused, 1=Playing
    bool pd_done = false;
    bool pd_play_on_awake = true;
    int32_t pd_wrap_mode = 0;        // DirectorWrapMode: 0=Hold, 1=Loop, 2=None
    int32_t pd_time_update_mode = 1; // DirectorUpdateMode: 0=DSPClock, 1=GameTime, 2=Unscaled, 3=Manual
    uint32_t pd_graph_version = 1u;
    double pd_time = 0.0;
    double pd_prev_time = 0.0;
    double pd_initial_time = 0.0;
    double pd_duration = 0.0;
    double pd_speed = 1.0;
    double pd_lead_time = 0.0;
    bool pd_propagate_set_time = false;
    bool pd_evaluated_initial = false;
    NativeAssetObject* pd_playable_asset = nullptr;
    float canvas_alpha = 1.0f;
    float cr_alpha = 1.0f;
    Color cr_color{1.0f, 1.0f, 1.0f, 1.0f};
    bool cr_cull = false;
    bool cr_cull_transparent_mesh = true;
    std::vector<Vec3> cr_mesh_positions;
    std::vector<uint32_t> cr_mesh_indices;
    bool canvas_interactable = true;
    bool canvas_blocks_raycasts = true;
    bool canvas_ignore_parent_groups = false;
    bool canvas_alpha_touched = false;
    int32_t canvas_render_mode = 0;
    float canvas_plane_distance = 100.0f;
    NativeAssetObject* canvas_world_camera = nullptr;
    int32_t canvas_sorting_order = 0;
    int32_t canvas_sorting_layer_id = 0;
    std::u16string canvas_sorting_layer_name_utf16 = u"Default";
    int32_t canvas_additional_shader_channels = 0;
    bool canvas_override_sorting = false;
    mutable int32_t canvas_render_order = -1;
    mutable int32_t cr_absolute_depth = -1;
    mutable int32_t cr_relative_depth = -1;
    int32_t canvas_scale_mode = 0;        // 0=ConstantPixelSize, 1=ScaleWithScreenSize
    int32_t canvas_screen_match_mode = 0; // 0=MatchWidthOrHeight, 1=Expand, 2=Shrink
    Vec2 canvas_ref_resolution{1920.0f, 1080.0f};
    float canvas_match_wh = 0.5f;
    float canvas_ref_pixels_per_unit = 100.0f;
    bool canvas_ref_ppu_set = false;

    // RectTransform layout (Unity Y-up normalized anchors + pixel deltas/pivot).
    Vec2 anchor_min{0.5f, 0.5f};
    Vec2 anchor_max{0.5f, 0.5f};
    Vec2 anchored_position{0.0f, 0.0f};
    Vec2 size_delta{100.0f, 100.0f};
    Vec2 pivot{0.5f, 0.5f};
    mutable Rect rt_last_screen_rect{};
    mutable Rect rt_last_clipped_rect{};
    mutable float rt_last_ui_scale = 1.0f;
    mutable uint64_t rt_last_screen_rect_gen = 0u;

    // Sprite metadata (class_id == 213).
    Rect sprite_rect{0.0f, 0.0f, 0.0f, 0.0f};
    Vec4 sprite_border{0.0f, 0.0f, 0.0f, 0.0f};
    Vec2 sprite_pivot{0.5f, 0.5f};
    float sprite_pixels_to_units = 100.0f;
    std::string sprite_tex_file_key;
    int64_t sprite_tex_path_id = 0;
    uint32_t sprite_tex_w = 0;
    uint32_t sprite_tex_h = 0;
    NativeAssetObject* sprite_texture = nullptr;

    // Renderer / SpriteRenderer state (class_id == 212 and Renderer subclasses).
    int32_t sorting_layer_id = 0;
    int32_t sorting_order = 0;
    bool renderer_enabled = true;
    NativeAssetObject* sr_sprite = nullptr;
    Color sr_color{1.0f, 1.0f, 1.0f, 1.0f};
    bool sr_flip_x = false;
    bool sr_flip_y = false;
    Vec2 sr_size{0.0f, 0.0f};
    bool sr_has_size = false;
    int32_t sr_draw_mode = 0; // UnityEngine.SpriteDrawMode: 0=Simple, 1=Sliced, 2=Tiled
    int32_t sr_mask_interaction = 0; // UnityEngine.SpriteMaskInteraction: 0=None, 1=Inside, 2=Outside
    bool sr_builtin_white_sprite = false; // Built-in white sprite fallback (e.g. unity_builtin_extra Square)
    // Texture2D format metadata (class_id == 28; Unity TextureFormat enum, e.g. 3=RGB24).
    int32_t tex_unity_format = 0;
    // Material shader metadata (class_id == 21; mat_blend_mode mirrors ShaderBlendKind/BlendMode).
    std::string mat_shader_name;
    int32_t mat_blend_mode = 0;
    bool mat_has_explicit_blend = false;
    // SpriteMask state (class_id == 331; shares sr_sprite / sr_builtin_white_sprite).
    float sm_alpha_cutoff = 0.2f;
    bool sm_custom_range = false;
    int32_t sm_front_sorting_layer_id = 0;
    int32_t sm_back_sorting_layer_id = 0;
    int32_t sm_front_sorting_order = 0;
    int32_t sm_back_sorting_order = 0;

    // Cached UGUI Image / RawImage / Text / Button / LayoutGroup / Mask fields captured on deserialize.
    bool ui_has_graphic = false;
    bool ui_is_raw_image = false;
    int32_t ui_image_type = 0; // UnityEngine.UI.Image.Type: 0=Simple, 1=Sliced, 2=Tiled, 3=Filled
    bool ui_preserve_aspect = false;
    float ui_fill_amount = 1.0f;
    int32_t ui_fill_method = 0; // 0=Horizontal, 1=Vertical, 2=Radial90, 3=Radial180, 4=Radial360
    int32_t ui_fill_origin = 0;
    bool ui_raycast_target = true;
    bool ui_has_mask = false;
    bool ui_show_mask_graphic = true;
    bool ui_has_rect_mask_2d = false;
    Color ui_color{1.0f, 1.0f, 1.0f, 1.0f};
    Rect ui_uv_rect{0.0f, 0.0f, 1.0f, 1.0f};
    NativeAssetObject* ui_sprite = nullptr;
    NativeAssetObject* ui_texture = nullptr;
    LayoutGroupSpec layout_group{};
    LayoutElementSpec layout_elem{};
    bool is_custom_layout_element = false;
    int32_t content_fit_h = 0; // ContentSizeFitter: 0=Unconstrained, 1=Min, 2=Preferred
    int32_t content_fit_v = 0;
    bool ui_has_text = false;
    bool ui_is_tmp = false;
    std::string ui_text;
    NativeAssetObject* ui_font_asset = nullptr;
    std::string ui_font_name;
    float ui_font_size = 0.0f; // 0 = unset (use live getter or sensible default)
    Color ui_text_color{1.0f, 1.0f, 1.0f, 1.0f};
    int32_t ui_text_alignment = -1; // -1 = unset (Center default for both UGUI Text & TMP)
    bool ui_text_wrap = true;
    int32_t ui_text_overflow_h = 0; // Text: 0=Wrap,1=Overflow; TMP: 0=Overflow,1+=Clip/Ellipsis
    int32_t ui_text_overflow_v = 0; // Text: 0=Truncate,1=Overflow
    bool ui_has_shadow = false;
    bool ui_is_outline = false;
    bool ui_use_graphic_alpha = true;
    Color ui_effect_color{0.0f, 0.0f, 0.0f, 0.5f};
    Vec2 ui_effect_distance{1.0f, -1.0f};
    bool is_button = false;
    bool is_toggle = false;
    bool is_dropdown = false;
    bool is_slider = false;
    bool is_scroll_rect = false;
    bool is_pointer_handler = false;
    uint8_t pointer_handler_mask = 0u; // 0x01=Enter, 0x02=Down, 0x04=Up, 0x08=Click, 0x10=Exit

    // MeshFilter / Renderer runtime bindings (class_id == 33 / 23 / 212).
    NativeAssetObject* mesh_filter_mesh = nullptr;
    std::vector<NativeAssetObject*> renderer_materials;

    // Generic MonoBehaviour lifecycle tracking (prefab templates never run Awake/Start/Update).
    int32_t execution_order = 0;
    // Lightweight 2D physics state (class_id 50/58/60/61/66/68/70).
    Vec2 rb2d_velocity{0.0f, 0.0f};
    float rb2d_angular_velocity = 0.0f;
    float rb2d_gravity_scale = 1.0f;
    float rb2d_drag = 0.0f;
    float rb2d_angular_drag = 0.05f;
    float rb2d_mass = 1.0f;
    int32_t rb2d_body_type = 0; // 0=Dynamic, 1=Kinematic, 2=Static
    int32_t rb2d_constraints = 0;
    bool rb2d_simulated = true;
    bool col2d_is_trigger = false;
    bool col2d_used_by_effector = false;
    Vec2 col2d_offset{0.0f, 0.0f};
    Vec2 col2d_size{1.0f, 1.0f};
    float col2d_radius = 0.5f;
    bool is_prefab_template = false;
    bool dont_destroy_on_load = false;
    int32_t scene_handle = 0; // 0 = asset/unassigned, >0 = loaded scene handle, -1 = DDOL
    bool async_op_done = true;
    float async_op_progress = 1.0f;
    bool async_op_allow_activation = true;
    int32_t async_op_priority = 0;
    bool awake_called = false;
    bool on_enable_called = false;
    bool start_called = false;
    bool destroyed = false;
};

static_assert(offsetof(NativeAssetObject, instance_id) == 8u,
              "instance_id must sit at byte offset 8 for UnityEngine.Object compatibility");

struct IcallBindingList;

// Bridges UnityEngine.Object, TextAsset, GameObject, Transform, ScriptableObject, and
// ResourcesAPIInternal::Load across the pure C11 ABI.
class UnityObjectBridge {
public:
    UnityObjectBridge();
    ~UnityObjectBridge();

    UnityObjectBridge(const UnityObjectBridge&) = delete;
    UnityObjectBridge& operator=(const UnityObjectBridge&) = delete;

    [[nodiscard]] Result<void> register_icalls(proscenia_script_host_t* host,
                                               AssetDatabase* assets,
                                               proscenia_vm_assembly_t core_module_assembly);
    void release_all(proscenia_script_host_t* host);
    // Materializes root GameObjects from a scene SerializedFile (e.g. "level0").
    [[nodiscard]] size_t materialize_scene(proscenia_script_host_t* host,
                                           const std::string& scene_file_name);
    // Fires InvokeCompletionEvent() on any pending AsyncOperation handles (e.g. InstantiateAsync).
    void pump_async_operations(proscenia_script_host_t* host);
    // Runs Awake -> OnEnable on active non-template MonoBehaviours in a hierarchy (Unity Instantiate semantics).
    void awaken_hierarchy_immediate(proscenia_script_host_t* host, NativeAssetObject* root);
    // Runs Awake -> OnEnable -> Start once on active non-template MonoBehaviours.
    void awaken_instantiated_behaviours(proscenia_script_host_t* host);
    // Invokes OnApplicationQuit() on active non-template MonoBehaviours at shutdown.
    void invoke_application_quit(proscenia_script_host_t* host);
    // Pulls interleaved float32 PCM samples from an AudioClip created with PCMReaderCallback.
    [[nodiscard]] bool invoke_audio_pcm_reader(proscenia_script_host_t* host,
                                               const NativeAssetObject& clip,
                                               uint32_t frame_count,
                                               std::vector<float>& out_interleaved) const;
    // Steps active StartCoroutine() IEnumerators once per frame (Unity coroutine semantics).
    void tick_coroutines(proscenia_script_host_t* host, float delta_seconds = 1.0f / 60.0f);
    // Invokes Update() on materialized active non-template MonoBehaviour instances.
    void tick_behaviour_update(proscenia_script_host_t* host, const std::string& full_name_filter = {});
    // Fires OnCanvasGroupChanged() down a GameObject hierarchy (Unity CanvasGroup.interactable contract).
    void notify_canvas_group_changed(proscenia_script_host_t* host, NativeAssetObject* root_go);
    // Fires OnRectTransformDimensionsChange() on a GameObject and stretched descendants when
    // RectTransform sizeDelta/anchors change its computed rect dimensions.
    void notify_rect_transform_dimensions_changed(proscenia_script_host_t* host,
                                                  NativeAssetObject* root_go);
    // Fires OnCanvasHierarchyChanged() down an active GameObject subtree when a Canvas is added,
    // toggled, or reparented (Unity UIBehaviour.OnCanvasHierarchyChanged contract).
    void notify_canvas_hierarchy_changed(proscenia_script_host_t* host, NativeAssetObject* root_go);
    // Fires OnTransformParentChanged() down an active GameObject subtree on Transform.SetParent.
    void notify_transform_parent_changed(proscenia_script_host_t* host, NativeAssetObject* root_go);
    // Invokes a zero-arg instance method on the first materialized MonoBehaviour matching full_name.
    [[nodiscard]] bool invoke_behaviour_method(proscenia_script_host_t* host,
                                               const std::string& full_name,
                                               const std::string& method_name,
                                               proscenia_error_buf_t* out_err);
    // Invokes UnityEngine.UI.Button.onClick.Invoke() on the given button component.
    [[nodiscard]] bool invoke_button_click(proscenia_script_host_t* host,
                                           const NativeAssetObject* btn_comp,
                                           proscenia_error_buf_t* out_err);
    // Updates UnityEngine.UI.Slider normalized value [0, 1] and invokes its visual/event update.
    [[nodiscard]] bool invoke_slider_set(proscenia_script_host_t* host,
                                         const NativeAssetObject* slider_comp,
                                         float normalized_value,
                                         proscenia_error_buf_t* out_err);
    // Returns the native RectTransform assigned to Slider.m_HandleRect (if any).
    [[nodiscard]] const NativeAssetObject* get_slider_handle_transform(
        proscenia_script_host_t* host, const NativeAssetObject& slider_comp) const;
    // Returns UnityEngine.UI.Slider.m_Direction (0=L->R, 1=R->L, 2=B->T, 3=T->B).
    [[nodiscard]] int32_t get_slider_direction(proscenia_script_host_t* host,
                                               const NativeAssetObject& slider_comp) const;
    // Returns true unless a UnityEngine.UI.Selectable explicitly reports non-interactable.
    [[nodiscard]] bool is_selectable_interactable(proscenia_script_host_t* host,
                                                  const NativeAssetObject* comp) const;
    // Dispatches generic EventSystem pointer/scroll callbacks (PointerEventData) to a component.
    // phase_mask bits: 1=Enter, 2=Down, 4=Up, 8=Click, 16=Exit, 32=Scroll.
    [[nodiscard]] bool invoke_pointer_handler(proscenia_script_host_t* host,
                                              const NativeAssetObject* comp,
                                              proscenia_error_buf_t* out_err,
                                              uint32_t phase_mask = 0xFu);
    // Clears EventSystem.current.currentSelectedGameObject via SetSelectedGameObject(null).
    // When only_if_inactive is true, only clears if the currently selected GameObject is dead or
    // inactive in the scene hierarchy.
    void clear_event_system_selection(proscenia_script_host_t* host,
                                      bool only_if_inactive = false);
    // Reads live text from UnityEngine.UI.Text or TMPro.TMP_Text (fallback: cached ui_text).
    [[nodiscard]] std::string read_live_ui_text(proscenia_script_host_t* host,
                                                const NativeAssetObject& comp) const;
    // Reads live font size / alignment from UnityEngine.UI.Text or TMPro.TMP_Text when available.
    [[nodiscard]] float read_live_ui_font_size(proscenia_script_host_t* host,
                                               const NativeAssetObject& comp) const;
    [[nodiscard]] int32_t read_live_ui_alignment(proscenia_script_host_t* host,
                                                 const NativeAssetObject& comp) const;
    // Reads live Graphic.m_Color (or TMP_Text.m_fontColor when is_tmp=true) with cached fallback.
    [[nodiscard]] Color read_live_ui_color(proscenia_script_host_t* host,
                                           const NativeAssetObject& comp,
                                           bool is_text = false, bool is_tmp = false) const;
    // Reads live Font or TMP_FontAsset attached to a Text/TMP_Text component.
    [[nodiscard]] const NativeAssetObject* read_live_ui_font(proscenia_script_host_t* host,
                                                             const NativeAssetObject& comp) const;
    [[nodiscard]] const NativeAssetObject* read_live_ui_sprite(proscenia_script_host_t* host,
                                                               const NativeAssetObject& comp) const;
    [[nodiscard]] const NativeAssetObject* read_live_ui_texture(
        proscenia_script_host_t* host, const NativeAssetObject& comp) const;
    [[nodiscard]] Rect read_live_ui_uv_rect(proscenia_script_host_t* host,
                                            const NativeAssetObject& comp) const;
    bool read_live_ui_material_st(proscenia_script_host_t* host, const NativeAssetObject& comp,
                                  Vec2& out_scale, Vec2& out_offset) const;
    // Screen size reported by Screen::get_width/height and Canvas::get_renderingDisplaySize.
    void set_screen_size(int32_t width, int32_t height) noexcept {
        screen_width_ = width > 0 ? width : 1280;
        screen_height_ = height > 0 ? height : 720;
    }
    // Application.Quit() state (never calls std::exit inside the engine).
    void request_quit(int32_t exit_code = 0) noexcept {
        quit_requested_ = true;
        quit_exit_code_ = exit_code;
    }
    [[nodiscard]] bool quit_requested() const noexcept { return quit_requested_; }
    [[nodiscard]] int32_t quit_exit_code() const noexcept { return quit_exit_code_; }
    void clear_quit_requested() noexcept {
        quit_requested_ = false;
        quit_exit_code_ = 0;
    }
    // Optional app identity (from app.info) used for default Unity storage paths and
    // Application.{companyName,productName,version}. Must be called before register_icalls().
    void set_app_identity(std::string company_utf8, std::string product_utf8,
                          std::string version_utf8 = {}) {
        app_company_utf8_ = std::move(company_utf8);
        app_product_utf8_ = std::move(product_utf8);
        app_version_utf8_ = std::move(version_utf8);
    }
    // Optional app-private paths for Application.{persistentDataPath,temporaryCachePath,
    // consoleLogPath}. Must be called before register_icalls().
    void set_storage_dirs(std::string persistent_dir_utf8, std::string cache_dir_utf8,
                          std::string log_path_utf8 = {}) {
        persistent_dir_override_ = std::move(persistent_dir_utf8);
        cache_dir_override_ = std::move(cache_dir_utf8);
        log_path_override_ = std::move(log_path_utf8);
    }
    struct DefaultStoragePaths {
        std::string persistent_dir;
        std::string cache_dir;
        std::string console_log_path;
    };
    // Resolves Unity-documented per-OS storage paths without creating directories on disk.
    [[nodiscard]] static DefaultStoragePaths resolve_default_storage_paths(
        std::string_view company_utf8, std::string_view product_utf8,
        std::string_view data_dir_utf8);
    [[nodiscard]] const std::string& data_path_utf8() const noexcept { return data_path_utf8_; }
    [[nodiscard]] const std::string& streaming_assets_path_utf8() const noexcept {
        return streaming_assets_path_utf8_;
    }
    [[nodiscard]] const std::string& persistent_data_path_utf8() const noexcept {
        return persistent_data_path_utf8_;
    }
    [[nodiscard]] const std::string& temporary_cache_path_utf8() const noexcept {
        return temp_cache_path_utf8_;
    }
    [[nodiscard]] const std::string& console_log_path_utf8() const noexcept {
        return console_log_path_utf8_;
    }
    [[nodiscard]] const std::string& app_company_utf8() const noexcept {
        return app_company_utf8_;
    }
    [[nodiscard]] const std::string& app_product_utf8() const noexcept {
        return app_product_utf8_;
    }
    // Generic legacy UnityEngine.Input state (mouse coordinates in Unity bottom-left pixels).
    void set_pointer_pos(float unity_x, float unity_y) noexcept {
        if (input_.mouse_held[0] &&
            (std::fabs(unity_x - input_.mouse_x) > 0.5f ||
             std::fabs(unity_y - input_.mouse_y) > 0.5f)) {
            input_.touch_moved = true;
        }
        input_.mouse_x = unity_x;
        input_.mouse_y = unity_y;
    }
    void set_mouse_button(int button, bool down) noexcept;
    void set_scroll_delta(float dx, float dy) noexcept {
        input_.scroll_x = dx;
        input_.scroll_y = dy;
    }
    void add_scroll_delta(float dx, float dy) noexcept {
        input_.scroll_x += dx;
        input_.scroll_y += dy;
    }
    void set_key(int unity_keycode, bool down) noexcept;
    void release_all_keys() noexcept;
    void pump_native_input(proscenia_script_host_t* host);
    static double nis_current_time_sec() noexcept;
    void end_input_frame() noexcept;
    [[nodiscard]] bool has_active_input_system_ui_module() const noexcept;
    uint64_t next_ui_layout_gen() noexcept { return ++ui_layout_gen_; }
    [[nodiscard]] uint64_t ui_layout_gen() const noexcept { return ui_layout_gen_; }

    [[nodiscard]] size_t loaded_object_count() const noexcept { return objects_.size(); }
    void dump_memory_stats() const;
    [[nodiscard]] const std::vector<std::unique_ptr<NativeAssetObject>>& objects() const noexcept {
        return objects_;
    }
    [[nodiscard]] const NativeAssetObject* find_go_by_name(std::string_view name) const noexcept;
    [[nodiscard]] std::string_view shader_prop_name(int32_t prop_id) const noexcept;
    [[nodiscard]] std::optional<float> get_material_float(const NativeAssetObject* mat,
                                                          std::string_view name) const noexcept;
    [[nodiscard]] std::optional<int32_t> get_material_int(const NativeAssetObject* mat,
                                                          std::string_view name) const noexcept;
    [[nodiscard]] std::optional<Color> get_material_color(const NativeAssetObject* mat,
                                                          std::string_view name) const noexcept;
    [[nodiscard]] const NativeAssetObject* get_material_texture(
        const NativeAssetObject* mat, std::string_view name) const noexcept;
    [[nodiscard]] bool get_material_tex_st(const NativeAssetObject* mat, std::string_view name,
                                           Vec2& out_scale, Vec2& out_offset) const noexcept;
    [[nodiscard]] double resolve_playable_director_duration(proscenia_script_host_t* host,
                                                            NativeAssetObject* pd) const noexcept;
    [[nodiscard]] std::string format_material_props(const NativeAssetObject* mat) const;

    struct NativeMeshData {
        std::vector<Vec3> positions;
        std::vector<Vec2> uvs;
        std::vector<Color> colors;
        std::vector<uint32_t> indices;
        std::vector<std::pair<uint32_t, uint32_t>> sub_meshes;
        int32_t submesh_count = 1;
    };
    struct NativePropBlock {
        std::vector<std::pair<int32_t, float>> floats;
        std::vector<std::pair<int32_t, int32_t>> ints;
        std::vector<std::pair<int32_t, Color>> colors;
        std::vector<std::pair<int32_t, const NativeAssetObject*>> textures;
    };
    [[nodiscard]] const NativeMeshData* get_mesh_data(const NativeAssetObject* mesh) const noexcept;
    [[nodiscard]] const NativeAssetObject* find_mesh_filter_mesh(
        const NativeAssetObject* go) const noexcept;
    [[nodiscard]] std::optional<float> get_renderer_float(const NativeAssetObject* rend,
                                                          std::string_view name) const noexcept;
    [[nodiscard]] std::optional<Color> get_renderer_color(const NativeAssetObject* rend,
                                                          std::string_view name) const noexcept;
    [[nodiscard]] const NativeAssetObject* get_renderer_texture(
        const NativeAssetObject* rend, std::string_view name) const noexcept;
    [[nodiscard]] const NativeAssetObject* get_renderer_material(
        const NativeAssetObject* rend) const noexcept;

    // Finds a native object header pointer if it belongs to this bridge.
    [[nodiscard]] const NativeAssetObject* find_native(const void* cached_ptr) const noexcept;
    [[nodiscard]] NativeAssetObject* find_native_mut(const void* cached_ptr) noexcept;
    // Returns true if obj is owned by this bridge and has not been destroyed.
    [[nodiscard]] bool is_object_alive(const NativeAssetObject* obj) const noexcept;
    // Resolves a Unity Transform.Find / FindRelativeTransformWithPath path from base.
    [[nodiscard]] static const NativeAssetObject* find_relative_transform(
        const NativeAssetObject* base, std::u16string_view path, bool active_only) noexcept;

    using AudioPlayCallback = std::function<void(const NativeAssetObject& source,
                                                 const NativeAssetObject& clip,
                                                 bool loop,
                                                 float volume,
                                                 bool one_shot)>;
    using AudioStopCallback = std::function<void(const NativeAssetObject& source)>;
    using TextureBoundCallback = std::function<void(const NativeAssetObject& material,
                                                    int32_t name_id,
                                                    const NativeAssetObject& texture)>;

    using AudioVolumeCallback =
        std::function<void(const NativeAssetObject& source, float effective_volume)>;
    using AudioSampleReadCallback =
        std::function<bool(const NativeAssetObject& clip, uint64_t offset_frames,
                           uint32_t frame_count, int32_t channel, float* out_samples)>;
    using ScreenModeCallback =
        std::function<void(int32_t width, int32_t height, int32_t fullscreen_mode)>;
    using ImageDecodeCallback = std::function<bool(const uint8_t* raw_data, size_t raw_len,
                                                   uint32_t& out_w, uint32_t& out_h,
                                                   std::vector<uint8_t>& out_rgba)>;
    using ScreenReadbackCallback =
        std::function<bool(uint32_t& out_w, uint32_t& out_h, std::vector<uint8_t>& out_rgba)>;
    using CameraRenderCallback =
        std::function<bool(const NativeAssetObject& camera, NativeAssetObject& target_rt)>;
    using TextureDestroyedCallback = std::function<void(const NativeAssetObject& texture_or_mat)>;
    using BundleUnloadedCallback =
        std::function<void(const std::string& file_key, bool unload_all)>;
    void set_audio_play_callback(AudioPlayCallback cb) { audio_play_cb_ = std::move(cb); }
    void set_audio_stop_callback(AudioStopCallback cb) { audio_stop_cb_ = std::move(cb); }
    void set_audio_volume_callback(AudioVolumeCallback cb) { audio_volume_cb_ = std::move(cb); }
    void set_audio_sample_read_callback(AudioSampleReadCallback cb) {
        audio_sample_cb_ = std::move(cb);
    }
    void set_audio_backend(AudioBackend* audio) noexcept { audio_backend_ = audio; }
    void tick_video_players(proscenia_script_host_t* host, float dt_seconds);
    bool prepare_video_player(proscenia_script_host_t* host, NativeAssetObject* vp);
    void play_video_player(proscenia_script_host_t* host, NativeAssetObject* vp);
    void pause_video_player(NativeAssetObject* vp);
    void stop_video_player(NativeAssetObject* vp);
    void seek_video_player(proscenia_script_host_t* host, NativeAssetObject* vp, double time_sec);
    void step_video_player_forward(proscenia_script_host_t* host, NativeAssetObject* vp);
    void release_video_player_runtime(NativeAssetObject* vp);
    [[nodiscard]] NativeAssetObject* get_video_player_output_texture(
        const NativeAssetObject* vp) const noexcept;
    [[nodiscard]] NativeAssetObject* ensure_video_player_internal_texture(
        proscenia_script_host_t* host, NativeAssetObject* vp);
    void set_screen_mode_callback(ScreenModeCallback cb) { screen_mode_cb_ = std::move(cb); }
    void set_fullscreen_mode(int32_t mode) noexcept { fullscreen_mode_ = mode; }
    [[nodiscard]] int32_t fullscreen_mode() const noexcept { return fullscreen_mode_; }
    void set_app_focused(bool focused) noexcept { app_focused_ = focused; }
    [[nodiscard]] bool app_focused() const noexcept { return app_focused_; }
    [[nodiscard]] float compute_audio_source_effective_volume(
        const NativeAssetObject* src, float extra_scale = 1.0f) const noexcept;
    void notify_audio_source_volume(const NativeAssetObject* src) const;
    void notify_all_audio_volumes(const NativeAssetObject* filter_mixer = nullptr) const;
    [[nodiscard]] float audio_listener_volume() const noexcept { return audio_listener_volume_; }
    [[nodiscard]] bool audio_listener_pause() const noexcept { return audio_listener_pause_; }
    void set_texture_bound_callback(TextureBoundCallback cb) { texture_bound_cb_ = std::move(cb); }
    void set_image_decode_callback(ImageDecodeCallback cb) { image_decode_cb_ = std::move(cb); }
    void set_screen_readback_callback(ScreenReadbackCallback cb) {
        screen_readback_cb_ = std::move(cb);
    }
    void set_camera_render_callback(CameraRenderCallback cb) { camera_render_cb_ = std::move(cb); }
    void set_texture_destroyed_callback(TextureDestroyedCallback cb) {
        texture_destroyed_cb_ = std::move(cb);
    }
    void set_bundle_unloaded_callback(BundleUnloadedCallback cb) {
        bundle_unloaded_cb_ = std::move(cb);
    }
    NativeAssetObject* attach_native(proscenia_script_host_t* host, proscenia_vm_object_t vm_obj,
                                     int32_t class_id, std::string name);

private:
    struct RectTransformHelper;
    static proscenia_script_status_t icall_obj_get_name_str(void* ud, proscenia_script_host_t* h,
                                                            uint32_t argc,
                                                            const proscenia_value_t* argv,
                                                            proscenia_value_t* out_res,
                                                            proscenia_error_buf_t* out_err);
    static proscenia_script_status_t icall_obj_get_name(void* ud, proscenia_script_host_t* h,
                                                        uint32_t argc,
                                                        const proscenia_value_t* argv,
                                                        proscenia_value_t* out_res,
                                                        proscenia_error_buf_t* out_err);
    static void append_icalls_core(IcallBindingList& out);
    static void append_icalls_graphics(IcallBindingList& out);
    static void append_icalls_ui(IcallBindingList& out);
    static void append_icalls_media(IcallBindingList& out);
    static void append_icalls_assets(IcallBindingList& out);
    static void append_icalls_2d_core(IcallBindingList& out);
    static void append_icalls_2d_vfx(IcallBindingList& out);

    proscenia_vm_assembly_t resolve_assembly(proscenia_script_host_t* host, const std::string& name);
    proscenia_vm_class_t resolve_class(proscenia_script_host_t* host, const std::string& asm_name,
                                    const std::string& ns, const std::string& cls_name);
    Result<NativeAssetObject*> materialize_object(
        proscenia_script_host_t* host, const ResolvedAssetRef& ref, proscenia_error_buf_t* out_err,
        int depth = 0,
        std::unordered_map<std::string, NativeAssetObject*>* clone_cache = nullptr);
    void deserialize_managed_fields(proscenia_script_host_t* host, proscenia_vm_object_t target_obj,
                                    const ResolvedAssetRef& ref, size_t custom_data_offset,
                                    const std::string& type_label, proscenia_error_buf_t* out_err,
                                    NativeAssetObject* owner_nat = nullptr,
                                    std::unordered_map<std::string, NativeAssetObject*>* clone_cache =
                                        nullptr);
    NativeAssetObject* clone_hierarchy(proscenia_script_host_t* host, NativeAssetObject* src,
                                       NativeAssetObject* new_parent_tr,
                                       proscenia_error_buf_t* out_err, bool awaken = true);
    proscenia_vm_object_t load_asset_bundle_from_file(proscenia_script_host_t* host,
                                                      const std::string& raw_path,
                                                      proscenia_error_buf_t* out_err);
    proscenia_vm_object_t load_asset_from_bundle_by_id(proscenia_script_host_t* host,
                                                        const NativeAssetObject* ab_nat,
                                                        int64_t target_pid,
                                                        std::string_view req_name,
                                                        proscenia_vm_object_t req_type,
                                                        proscenia_error_buf_t* out_err);
    proscenia_vm_object_t load_asset_from_bundle(proscenia_script_host_t* host,
                                                 const NativeAssetObject* ab_nat,
                                                 std::string_view req_name,
                                                 proscenia_vm_object_t req_type,
                                                 proscenia_error_buf_t* out_err);

    AssetDatabase* assets_ = nullptr;
    proscenia_vm_assembly_t core_module_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_text_asset_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_game_object_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_transform_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_rect_transform_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_component_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_camera_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_canvas_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_canvas_group_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_canvas_renderer_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_audio_mixer_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_audio_mixer_group_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_audio_clip_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_audio_source_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_audio_listener_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_texture2d_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_sprite_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_sprite_renderer_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_sprite_mask_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_mesh_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_mesh_filter_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_mesh_renderer_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_material_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_shader_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_font_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_animation_curve_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_gradient_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_property_name_ = PROSCENIA_VM_HANDLE_NULL;
    bool property_name_lookup_attempted_ = false;
    proscenia_vm_class_t cls_animator_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_runtime_anim_ctrl_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_animation_clip_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_animation_event_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_anim_clip_info_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_anim_state_info_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_class_t cls_player_loop_internal_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_gc_handle_t cached_rp_gc_handle_ = PROSCENIA_VM_HANDLE_NULL;
    bool rp_lookup_attempted_ = false;
    proscenia_vm_gc_handle_t cached_rp_global_gc_handle_ = PROSCENIA_VM_HANDLE_NULL;
    bool rp_global_lookup_attempted_ = false;
    proscenia_vm_gc_handle_t builtin_white_tex_gc_ = PROSCENIA_VM_HANDLE_NULL;
    proscenia_vm_gc_handle_t builtin_shader_gc_ = PROSCENIA_VM_HANDLE_NULL;
    int32_t next_instance_id_ = 1;
    std::vector<std::unique_ptr<NativeAssetObject>> objects_;
    std::unordered_map<const void*, NativeAssetObject*> by_ptr_;
    std::unordered_map<std::string, NativeAssetObject*> by_resource_key_;
    std::unordered_map<std::string, NativeAssetObject*> by_asset_key_;
    std::unordered_map<const NativeAssetObject*,
                       std::vector<std::pair<int32_t, NativeAssetObject*>>>
        material_textures_;
    std::unordered_map<const NativeAssetObject*, std::vector<std::pair<int32_t, Vec2>>>
        material_tex_offsets_;
    std::unordered_map<const NativeAssetObject*, std::vector<std::pair<int32_t, Vec2>>>
        material_tex_scales_;
    std::unordered_map<const NativeAssetObject*, NativeMeshData> meshes_;
    struct NativeAnimEvent {
        float time = 0.0f;
        std::string function_name;
        std::string string_param;
        NativeAssetObject* obj_param = nullptr;
        float float_param = 0.0f;
        int32_t int_param = 0;
        int32_t msg_options = 0;
    };
    struct NativeAnimClipData {
        struct StreamedKey {
            uint32_t curve_idx = 0;
            float coeff[4]{};
        };
        struct StreamedFrame {
            float time = 0.0f;
            std::vector<StreamedKey> keys;
        };
        struct GenericBinding {
            uint32_t path_hash = 0;
            uint32_t attr_hash = 0;
            int32_t type_id = 0;
            uint8_t custom_type = 0;
            uint8_t is_pptr = 0;
            uint8_t is_int = 0;
        };
        float start_time = 0.0f;
        float stop_time = 0.0f;
        float sample_rate = 30.0f;
        bool legacy = false;
        bool looping = false;
        uint32_t streamed_curve_count = 0;
        uint32_t streamed_discrete_count = 0;
        int32_t dense_frame_count = 0;
        uint32_t dense_curve_count = 0;
        float dense_sample_rate = 30.0f;
        float dense_begin_time = 0.0f;
        std::vector<float> dense_samples;
        std::vector<float> const_curves;
        std::vector<StreamedFrame> streamed_frames;
        std::vector<GenericBinding> bindings;
        std::vector<NativeAssetObject*> pptr_curve_mapping;
        std::vector<NativeAnimEvent> events;
    };
    struct NativeAnimCondition {
        uint32_t mode = 0;
        uint32_t event_id = 0;
        float threshold = 0.0f;
    };
    struct NativeAnimTransition {
        uint32_t dst_state = 0;
        float duration = 0.0f;
        float offset = 0.0f;
        float exit_time = 0.0f;
        bool has_exit_time = false;
        bool can_transition_to_self = true;
        std::vector<NativeAnimCondition> conditions;
    };
    struct NativeAnimParamDef {
        uint32_t id = 0;
        uint32_t type = 0;
        float def_float = 0.0f;
        int32_t def_int = 0;
        bool def_bool = false;
    };
    struct NativeAnimState {
        int32_t layer_index = 0;
        uint32_t name_hash = 0;
        uint32_t full_path_hash = 0;
        float speed = 1.0f;
        int32_t clip_index = -1;
        bool loop = false;
        std::vector<NativeAnimTransition> transitions;
    };
    struct NativeAnimControllerData {
        std::vector<NativeAssetObject*> clips;
        std::vector<NativeAssetObject*> behaviours;
        std::vector<NativeAnimState> states;
        std::vector<std::vector<NativeAnimTransition>> any_transitions_by_layer;
        std::vector<NativeAnimParamDef> params;
        std::vector<int32_t> default_state_by_layer;
        std::vector<float> layer_default_weights;
        int32_t default_state_index = 0;
        std::unordered_map<uint32_t, std::string> tos;
    };
    struct NativeAnimatorState {
        NativeAssetObject* controller = nullptr;
        int32_t cur_state_index = 0;
        float state_time = 0.0f;
        float speed = 1.0f;
        bool initialized_smbs = false;
        bool path_cache_built = false;
        std::vector<float> layer_weights;
        std::vector<int32_t> cur_state_by_layer;
        std::vector<float> state_time_by_layer;
        std::unordered_map<uint32_t, float> param_floats;
        std::unordered_map<uint32_t, int32_t> param_ints;
        std::unordered_map<uint32_t, bool> param_bools;
        std::unordered_set<uint32_t> param_triggers;
        std::unordered_map<uint32_t, NativeAssetObject*> path_go_cache;
    };
    struct CachedAnimField {
        proscenia_vm_method_t setter = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_class_t value_class = PROSCENIA_VM_HANDLE_NULL;
        uint32_t field_id = 0;
        proscenia_field_kind_t kind = PROSCENIA_FIELD_F32;
        uint8_t mode = 0; // 0=miss, 1=field, 2=setter_method, 3=color_struct
    };
    struct DirectorSceneBinding {
        NativeAssetObject* key = nullptr;
        NativeAssetObject* value = nullptr;
    };
    struct DirectorExposedReference {
        int32_t id = 0; // Deterministic hash of exposedName string (matches UnityEngine.PropertyName).
        NativeAssetObject* value = nullptr;
    };
    struct NativeTimelineClip {
        double start = 0.0;
        double duration = 0.0;
        double clip_in = 0.0;
        double time_scale = 1.0;
        int32_t pre_extrap = 0;  // TimelineClip.ClipExtrapolation: 0=None, 1=Hold, 2=Loop, 3=PingPong, 4=Continue
        int32_t post_extrap = 0;
        NativeAssetObject* asset = nullptr;
    };
    enum class TimelineTrackKind : uint8_t {
        Other = 0,
        Group = 1,
        Animation = 2,
        Activation = 3,
        Control = 4,
        Audio = 5,
    };
    struct NativeTimelineTrack {
        TimelineTrackKind kind = TimelineTrackKind::Other;
        bool muted = false;
        std::vector<NativeAssetObject*> children;
        std::vector<NativeTimelineClip> clips;
        NativeAssetObject* infinite_clip = nullptr;
        double infinite_clip_time_offset = 0.0;
        int32_t infinite_pre_extrap = 0;
        int32_t infinite_post_extrap = 0;
        Vec3 infinite_clip_offset_pos{0.0f, 0.0f, 0.0f};
        Vec3 infinite_clip_offset_euler{0.0f, 0.0f, 0.0f};
        Vec3 track_offset_pos{0.0f, 0.0f, 0.0f};
        Vec3 track_offset_euler{0.0f, 0.0f, 0.0f};
        int32_t track_offset_mode = 0; // TrackOffset: 0=ApplyTransformOffsets, 1=ApplySceneOffsets, 2=Auto
        int32_t activation_post_playback = 3; // 0=Active, 1=Inactive, 2=Revert, 3=LeaveAsIs
        float audio_volume = 1.0f;
    };
    struct NativeTimelineAsset {
        std::vector<NativeAssetObject*> tracks;
        double fixed_duration = 0.0;
        int32_t duration_mode = 0; // 0=BasedOnClips, 1=FixedLength
    };
    struct NativeAnimPlayableAsset {
        NativeAssetObject* clip = nullptr;
        int32_t loop_mode = 0; // 0=UseSourceAsset, 1=On, 2=Off
        Vec3 offset_pos{0.0f, 0.0f, 0.0f};
        Vec3 offset_euler{0.0f, 0.0f, 0.0f};
    };
    struct NativeControlPlayableAsset {
        int32_t source_go_exposed_id = 0;
        NativeAssetObject* source_go_default = nullptr;
        NativeAssetObject* prefab_go = nullptr;
        bool update_particle = true;
        bool update_director = true;
        bool update_itime_control = true;
        bool search_hierarchy = false;
        bool active = true;
        int32_t post_playback = 2;      // Activation: 0=Active, 1=Inactive, 2=Revert, 3=LeaveAsIs
        int32_t director_on_clip_end = 0; // DirectorControl: 0=Pause, 1=Stop, 2=Continue
    };
    struct NativeAudioPlayableAsset {
        NativeAssetObject* clip = nullptr;
        bool loop = false;
        float volume = 1.0f;
    };
    struct NativeAudioMixerData {
        struct GroupEntry {
            int32_t parent_index = -1;
            uint32_t volume_index = 0;
            uint32_t pitch_index = 0;
            bool mute = false;
            std::string name;
            std::array<uint8_t, 16> guid{};
            NativeAssetObject* group_obj = nullptr;
        };
        std::vector<GroupEntry> groups;
        std::vector<float> default_values;
        std::unordered_map<uint32_t, uint32_t> exposed_crc_to_param_index;
        std::unordered_map<uint32_t, float> param_overrides;
        std::unordered_map<std::string, float> unmapped_overrides;
        NativeAssetObject* master_group = nullptr;
        std::vector<NativeAssetObject*> group_objects;
    };
    struct NativeDirectorRuntime {
        std::unordered_map<const NativeAssetObject*, bool> activation_initial_active;
        std::unordered_map<const NativeAssetObject*, bool> control_initial_active;
        std::unordered_map<const NativeAssetObject*, std::pair<Vec3, Quat>> scene_offset_initial_trs;
        std::unordered_set<uint64_t> audio_clips_triggered;
        std::unordered_map<const NativeAssetObject*,
                           std::unordered_map<uint32_t, NativeAssetObject*>>
            path_cache_by_root;
    };
    struct PlayerLoopCallback {
        proscenia_vm_gc_handle_t delegate_gc = PROSCENIA_VM_HANDLE_NULL;
        std::string phase_name;
    };
    std::unordered_map<const NativeAssetObject*, NativeAnimClipData> anim_clips_;
    std::unordered_map<const NativeAssetObject*, NativeAnimControllerData> anim_controllers_;
    std::unordered_map<const NativeAssetObject*, NativeAnimatorState> animators_;
    std::unordered_map<const NativeAssetObject*, std::vector<DirectorSceneBinding>>
        pd_scene_bindings_;
    std::unordered_map<const NativeAssetObject*, std::vector<DirectorExposedReference>>
        pd_exposed_references_;
    std::unordered_map<const NativeAssetObject*, NativeTimelineAsset> timeline_assets_;
    std::unordered_map<const NativeAssetObject*, NativeTimelineTrack> timeline_tracks_;
    std::unordered_map<const NativeAssetObject*, NativeAnimPlayableAsset> anim_playable_assets_;
    std::unordered_map<const NativeAssetObject*, NativeControlPlayableAsset> control_playable_assets_;
    std::unordered_map<const NativeAssetObject*, NativeAudioPlayableAsset> audio_playable_assets_;
    std::unordered_map<const NativeAssetObject*, NativeAudioMixerData> audio_mixers_;
    float audio_listener_volume_ = 1.0f;
    bool audio_listener_pause_ = false;
    std::unordered_map<const NativeAssetObject*, NativeDirectorRuntime> pd_runtime_;
    std::unordered_map<uint64_t, CachedAnimField> anim_field_cache_;
    std::unordered_map<const NativeAssetObject*, std::vector<float>> clip_pcm_samples_;
    std::vector<PlayerLoopCallback> player_loop_callbacks_;
    proscenia_vm_gc_handle_t current_player_loop_gc_ = PROSCENIA_VM_HANDLE_NULL;
    float last_delta_time_ = 1.0f / 60.0f;
    bool in_canvas_will_render_ = false;
    void step_audio_sources(float dt) noexcept;
    void evaluate_anim_clip_on_hierarchy(
        proscenia_script_host_t* host, const NativeAnimClipData& clip_data, float sample_t,
        NativeAssetObject* root_go,
        std::unordered_map<uint32_t, NativeAssetObject*>& path_go_cache,
        const Vec3* root_offset_pos = nullptr, const Quat* root_offset_rot = nullptr);
    void evaluate_playable_director(proscenia_script_host_t* host, NativeAssetObject* pd,
                                    double time_sec, int depth = 0);
    void apply_playable_director_post_playback(proscenia_script_host_t* host,
                                               NativeAssetObject* pd, int depth = 0);
    bool is_timeline_track_muted(proscenia_script_host_t* host, const NativeAssetObject* track_nat,
                                 const NativeTimelineTrack& tr) const noexcept;
    void step_animators(proscenia_script_host_t* host, float dt);
    void step_physics_2d(proscenia_script_host_t* host, float fixed_dt);
    void load_physics2d_settings();
    void step_playable_directors(proscenia_script_host_t* host, float dt);
    void invoke_player_loop_callbacks(proscenia_script_host_t* host);
    void invoke_canvas_will_render(proscenia_script_host_t* host);
    const NativeAssetObject* find_by_instance_id(int32_t instance_id) const noexcept;
    std::array<uint32_t, 32> physics2d_layer_matrix_{
        0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
        0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
        0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
        0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
        0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
        0xFFFFFFFFu, 0xFFFFFFFFu,
    };
    bool physics2d_settings_loaded_ = false;
    std::unordered_set<uint64_t> ignored_collider_pairs_2d_;
    std::unordered_set<uint64_t> active_triggers_2d_;
    std::unordered_set<uint64_t> active_collisions_2d_;
    std::unordered_map<const NativeAssetObject*, NativePropBlock> renderer_mpbs_;
    std::unordered_map<std::string, int32_t> shader_prop_ids_;
    std::vector<std::string> shader_prop_names_;
    int32_t next_shader_prop_id_ = 1;
    int32_t intern_shader_prop_id(std::string_view name);
    std::unordered_map<const NativeAssetObject*, std::vector<std::pair<int32_t, float>>>
        material_floats_;
    std::unordered_map<const NativeAssetObject*, std::vector<std::pair<int32_t, Color>>>
        material_colors_;
    std::unordered_map<const NativeAssetObject*, std::vector<std::pair<int32_t, int32_t>>>
        material_ints_;
    std::unordered_map<int64_t, NativeAssetObject*> builtin_meshes_;
    std::unordered_map<std::string, proscenia_vm_assembly_t> assemblies_;
    std::unordered_map<std::string, proscenia_vm_class_t> classes_;
    std::string app_company_utf8_;
    std::string app_product_utf8_;
    std::string app_version_utf8_;
    std::string data_path_utf8_;
    std::string streaming_assets_path_utf8_;
    std::string persistent_data_path_utf8_;
    std::string temp_cache_path_utf8_;
    std::string console_log_path_utf8_;
    std::u16string app_company_utf16_;
    std::u16string app_product_utf16_;
    std::u16string app_version_utf16_;
    std::u16string data_path_utf16_;
    std::u16string streaming_assets_path_utf16_;
    std::u16string persistent_data_path_utf16_;
    std::u16string temp_cache_path_utf16_;
    std::u16string console_log_path_utf16_;
    std::string persistent_dir_override_;
    std::string cache_dir_override_;
    std::string log_path_override_;
    struct PendingAsyncOp {
        NativeAssetObject* native = nullptr;
        proscenia_vm_gc_handle_t op_gc_handle = PROSCENIA_VM_HANDLE_NULL;
    };
    std::vector<PendingAsyncOp> pending_async_ops_;
    struct LoadedSceneEntry {
        int32_t handle = 0;
        int32_t build_index = -1;
        std::string name;
        std::string path;
        std::string file_name;
        std::u16string name_utf16;
        std::u16string path_utf16;
        bool is_loaded = false;
    };
    struct PendingSceneLoad {
        int32_t target_build_index = -1;
        std::string target_scene_name;
        std::string target_scene_path;
        std::string target_file_name;
        int32_t load_mode = 0; // 0=Single, 1=Additive
        bool must_complete_next_frame = false;
        NativeAssetObject* op_native = nullptr;
        proscenia_vm_gc_handle_t op_gc_handle = PROSCENIA_VM_HANDLE_NULL;
    };
    std::vector<LoadedSceneEntry> loaded_scenes_;
    std::vector<PendingSceneLoad> pending_scene_loads_;
    int32_t next_scene_handle_ = 1;
    int32_t active_scene_handle_ = 0;
    int32_t current_materializing_scene_handle_ = 0;
    std::u16string last_scene_query_utf16_;
    bool resolve_build_scene(std::string_view scene_name, int32_t build_index,
                             int32_t& out_index, std::string& out_name, std::string& out_path,
                             std::string& out_file) const;
    void mark_dont_destroy_on_load(NativeAssetObject* nat);
    void execute_scene_load(proscenia_script_host_t* host, PendingSceneLoad& req);
    void unload_scene_by_handle(proscenia_script_host_t* host, int32_t handle);
    void invoke_scene_manager_callbacks(proscenia_script_host_t* host, int32_t loaded_handle,
                                        int32_t load_mode, int32_t prev_active_handle,
                                        int32_t new_active_handle);
    void invoke_scene_unloaded_callback(proscenia_script_host_t* host, int32_t unloaded_handle);
    [[nodiscard]] const LoadedSceneEntry* find_loaded_scene(int32_t handle) const noexcept;
    [[nodiscard]] static std::string scene_stem_from_path(std::string_view path);
    enum class VideoEventKind : uint8_t {
        PrepareCompleted,
        Started,
        LoopPointReached,
        FrameReady
    };
    struct PendingVideoEvent {
        NativeAssetObject* native = nullptr;
        VideoEventKind kind = VideoEventKind::PrepareCompleted;
        uint32_t generation = 0;
        int32_t delay_ticks = 0;
        int64_t frame_index = -1;
    };
    std::vector<PendingVideoEvent> pending_video_events_;
    struct VideoPlayerRuntime;
    std::unordered_map<NativeAssetObject*, std::unique_ptr<VideoPlayerRuntime>> video_players_;
    AudioBackend* audio_backend_ = nullptr;
    struct ActiveCoroutine {
        NativeAssetObject* owner = nullptr;
        std::string method_name;
        proscenia_vm_gc_handle_t coroutine_gc = PROSCENIA_VM_HANDLE_NULL;
        std::vector<proscenia_vm_gc_handle_t> stack;
        proscenia_vm_gc_handle_t waiting_co_gc = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_gc_handle_t waiting_async_gc = PROSCENIA_VM_HANDLE_NULL;
        float wait_timer = 0.0f;
        bool cancelled = false;
    };
    proscenia_vm_object_t start_coroutine_enumerator(proscenia_script_host_t* host,
                                                     NativeAssetObject* owner,
                                                     proscenia_vm_object_t enum_obj,
                                                     const std::string& method_name,
                                                     proscenia_error_buf_t* out_err);
    void release_coroutine_handles(proscenia_script_host_t* host, ActiveCoroutine& co);
    void inspect_coroutine_yield(proscenia_script_host_t* host, size_t co_index,
                                 proscenia_vm_object_t enum_obj, proscenia_vm_class_t enum_cls,
                                 int depth);
    struct PendingDestroy {
        NativeAssetObject* native = nullptr;
        float remaining = 0.0f;
    };
    std::vector<PendingDestroy> pending_destroys_;
    void destroy_native_object(proscenia_script_host_t* host, NativeAssetObject* nat);
    void flush_pending_destroys(proscenia_script_host_t* host, float delta_seconds);
    void unload_asset_bundle(proscenia_script_host_t* host, NativeAssetObject* ab_nat,
                             bool unload_all);
    std::vector<ActiveCoroutine> coroutines_;
    AudioPlayCallback audio_play_cb_;
    AudioStopCallback audio_stop_cb_;
    AudioVolumeCallback audio_volume_cb_;
    AudioSampleReadCallback audio_sample_cb_;
    ScreenModeCallback screen_mode_cb_;
    TextureBoundCallback texture_bound_cb_;
    ImageDecodeCallback image_decode_cb_;
    ScreenReadbackCallback screen_readback_cb_;
    CameraRenderCallback camera_render_cb_;
    TextureDestroyedCallback texture_destroyed_cb_;
    BundleUnloadedCallback bundle_unloaded_cb_;
    struct TempRtPoolEntry {
        NativeAssetObject* nat = nullptr;
        int32_t width = 0;
        int32_t height = 0;
        int32_t graphics_format = 0;
        int32_t depth_format = 0;
    };
    std::vector<TempRtPoolEntry> temp_rt_pool_;
    std::unordered_map<std::string, int32_t> prefs_int_;
    std::unordered_map<std::string, float> prefs_float_;
    std::unordered_map<std::string, std::string> prefs_str_;
    int32_t screen_width_ = 1280;
    int32_t screen_height_ = 720;
    bool quit_requested_ = false;
    int32_t quit_exit_code_ = 0;
    void* active_rt_ptr_ = nullptr;
    int32_t fullscreen_mode_ = 3; // FullScreenMode.Windowed
    bool app_focused_ = true;
    struct InputState {
        float mouse_x = 0.0f;
        float mouse_y = 0.0f;
        float prev_mouse_x = 0.0f;
        float prev_mouse_y = 0.0f;
        float touch_down_x = 0.0f;
        float touch_down_y = 0.0f;
        bool touch_moved = false;
        float scroll_x = 0.0f;
        float scroll_y = 0.0f;
        bool mouse_held[5]{};
        bool mouse_down[5]{};
        bool mouse_up[5]{};
        std::unordered_set<int> keys_held;
        std::unordered_set<int> keys_down;
        std::unordered_set<int> keys_up;
        bool any_key_down = false;
    } input_;
    struct NativeInputBridgeState {
        bool has_device_cb = false;
        bool devices_notified = false;
        bool pumping = false;
        bool needs_empty_flush = false;
        bool last_btn0 = false;
        bool last_btn1 = false;
        bool last_btn2 = false;
        float last_mx = -1.0f;
        float last_my = -1.0f;
        float last_scroll_x = 0.0f;
        float last_scroll_y = 0.0f;
        uint8_t last_keys[14]{};
        uint32_t next_event_id = 1u;
        proscenia_vm_class_t nis_cls = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_notify_dev = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_notify_before = PROSCENIA_VM_HANDLE_NULL;
        proscenia_vm_method_t m_notify_upd = PROSCENIA_VM_HANDLE_NULL;
    } nis_state_;
    struct DownloadHandlerState {
        std::vector<uint8_t> bytes;
        std::u16string text_u16;
        bool is_asset_bundle = false;
        bool auto_load_asset_bundle = false;
        bool is_complete = false;
        std::string bundle_url;
        std::string bundle_path;
        proscenia_vm_gc_handle_t asset_bundle_gc = PROSCENIA_VM_HANDLE_NULL;
    };
    struct WebRequestState {
        std::string url;
        std::string method = "GET";
        std::string error;
        std::u16string error_u16;
        std::u16string url_u16;
        std::vector<uint8_t> body;
        uint64_t downloaded_bytes = 0;
        DownloadHandlerState* download_handler = nullptr;
        int64_t response_code = -1;
        int32_t result = 0; // 0=InProgress, 1=Success, 2=ConnectionError, 3=ProtocolError
        bool done = false;
        bool started = false;
    };
    struct LoadedAssetBundle {
        std::string path;
        const LoadedSerializedFile* sf_ptr = nullptr;
        LoadedSerializedFile sf_owner;
        std::vector<std::pair<std::string, PPtr>> container;
        std::unordered_map<int64_t, proscenia_vm_gc_handle_t> cached_assets;
        bool loaded_sf = false;
    };
    struct AssetBundleManifestState {
        std::vector<std::string> all_names;
        std::vector<std::string> variant_names;
        std::unordered_map<std::string, int32_t> id_by_name;
        std::unordered_map<int32_t, std::string> name_by_id;
        std::unordered_map<int32_t, std::array<uint8_t, 16>> hash_by_id;
        std::unordered_map<int32_t, std::vector<int32_t>> deps_by_id;
    };
    std::vector<std::unique_ptr<DownloadHandlerState>> download_handlers_;
    std::unordered_map<void*, DownloadHandlerState*> download_handler_by_ptr_;
    std::vector<std::unique_ptr<WebRequestState>> web_requests_;
    std::unordered_map<void*, WebRequestState*> web_request_by_ptr_;
    std::unordered_map<const NativeAssetObject*, std::unique_ptr<LoadedAssetBundle>> asset_bundles_;
    std::unordered_map<const NativeAssetObject*, std::unique_ptr<AssetBundleManifestState>>
        asset_bundle_manifests_;
    std::unordered_map<const NativeAssetObject*, std::vector<proscenia_vm_gc_handle_t>>
        ab_request_assets_;
    bool tag_manager_loaded_ = false;
    std::vector<std::string> tag_names_;
    std::vector<std::string> layer_names_utf8_;
    std::vector<std::u16string> layer_names_utf16_;
    void ensure_tag_manager_loaded();
    [[nodiscard]] std::string resolve_tag_name(uint16_t tag_id);
    std::u16string last_json_utf16_;
    std::vector<uint8_t> last_encoded_png_;
    std::unordered_set<NativeAssetObject*> rect_dim_notify_active_;
    std::unordered_set<NativeAssetObject*> canvas_hier_notify_active_;
    std::unordered_set<NativeAssetObject*> parent_change_notify_active_;
    uint64_t ui_layout_gen_ = 0u;
};

} // namespace proscenia
