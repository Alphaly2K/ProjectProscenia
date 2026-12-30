#pragma once

#include "proscenia/assets/unity_version.hpp"
#include "proscenia/core/math.hpp"
#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace proscenia {

struct PPtr {
    int32_t file_id = 0; // 0 = same SerializedFile, >0 = 1-based index into externals[]
    int64_t path_id = 0;
};

struct StreamingInfo {
    uint64_t offset = 0;
    uint32_t size = 0;
    std::string path;
};

struct GameObjectAsset {
    std::vector<PPtr> components;
    uint32_t layer = 0;
    std::string name;
    uint16_t tag = 0;
    bool is_active = true;
};

struct TransformAsset {
    PPtr game_object;
    Quat local_rotation = Quat::identity();
    Vec3 local_position = Vec3::zero();
    Vec3 local_scale = Vec3::one();
    std::vector<PPtr> children;
    PPtr father;
};

struct MonoScriptAsset {
    std::string name;
    int32_t execution_order = 0;
    std::string class_name;
    std::string namespace_name;
    std::string assembly_name;
};

struct TextAssetData {
    std::string name;
    std::vector<uint8_t> script;
};

struct Texture2DMeta {
    std::string name;
    int32_t width = 0;
    int32_t height = 0;
    uint32_t complete_image_size = 0;
    int32_t texture_format = 0;
    int32_t mip_count = 0;
    bool is_readable = false;
    size_t image_data_offset = 0; // Offset within Texture2D object payload.
    uint32_t image_data_size = 0;
    StreamingInfo stream_data;
};

struct AudioClipMeta {
    std::string name;
    int32_t load_type = 0;
    int32_t channels = 0;
    int32_t frequency = 0;
    int32_t bits_per_sample = 0;
    float length_seconds = 0.0f;
    bool is_tracker_format = false;
    int32_t subsound_index = 0;
    bool preload_audio_data = false;
    bool load_in_background = false;
    bool legacy_3d = false;
    std::string resource_source;
    uint64_t resource_offset = 0;
    uint64_t resource_size = 0;
    int32_t compression_format = 0;
};

struct VideoClipAsset {
    std::string name;
    std::string original_path;
    uint32_t proxy_width = 0;
    uint32_t proxy_height = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pixel_aspect_ratio_num = 1;
    uint32_t pixel_aspect_ratio_den = 1;
    double frame_rate = 0.0;
    uint64_t frame_count = 0;
    int32_t format = 0;
    std::vector<uint16_t> audio_channel_counts;
    std::vector<uint32_t> audio_sample_rates;
    std::vector<std::string> audio_languages;
    std::string resource_source;
    uint64_t resource_offset = 0;
    uint64_t resource_size = 0;
    bool has_split_alpha = false;
    bool srgb = true;
};

struct VideoPlayerAsset {
    PPtr game_object;
    bool enabled = true;
    PPtr video_clip;
    float target_camera_alpha = 1.0f;
    int32_t target_camera_3d_layout = 0;
    PPtr target_camera;
    PPtr target_texture;
    PPtr target_material_renderer;
    std::string target_material_property;
    int32_t render_mode = 1;
    int32_t aspect_ratio = 2;
    int32_t data_source = 0;
    int32_t time_update_mode = 2;
    float playback_speed = 1.0f;
    int32_t audio_output_mode = 2;
    std::vector<PPtr> target_audio_sources;
    std::vector<float> direct_audio_volumes;
    std::string url;
    std::vector<uint8_t> enabled_audio_tracks;
    std::vector<uint8_t> direct_audio_mutes;
    uint16_t controlled_audio_track_count = 1;
    bool play_on_awake = false;
    bool skip_on_drop = true;
    bool looping = false;
    bool wait_for_first_frame = true;
};

struct RectTransformAsset {
    TransformAsset transform;
    Vec2 anchor_min;
    Vec2 anchor_max;
    Vec2 anchored_position;
    Vec2 size_delta;
    Vec2 pivot;
};

struct CanvasAsset {
    PPtr game_object;
    bool enabled = true;
    int32_t render_mode = 0;
    PPtr camera;
    float plane_distance = 100.0f;
    bool pixel_perfect = false;
    bool override_sorting = false;
    int32_t sorting_layer_id = 0;
    int16_t sorting_order = 0;
    int8_t target_display = 0;
};

struct CanvasGroupAsset {
    PPtr game_object;
    bool enabled = true;
    float alpha = 1.0f;
    bool interactable = true;
    bool blocks_raycasts = true;
    bool ignore_parent_groups = false;
};

struct CameraAsset {
    PPtr game_object;
    bool enabled = true;
    uint32_t clear_flags = 1;
    Color background_color{};
    Rect normalized_viewport{0.0f, 0.0f, 1.0f, 1.0f};
    float near_clip = 0.3f;
    float far_clip = 1000.0f;
    float field_of_view = 60.0f;
    bool orthographic = false;
    float orthographic_size = 5.0f;
    float depth = 0.0f;
    uint32_t culling_mask = 0xFFFFFFFFu;
    PPtr target_texture{};
};

struct MonoBehaviourHeader {
    PPtr game_object;
    bool enabled = true;
    PPtr script;
    std::string name;
    size_t custom_data_offset = 0;
};

struct SpriteAsset {
    std::string name;
    Rect rect;
    Vec2 offset;
    Vec4 border;
    float pixels_to_units = 100.0f;
    Vec2 pivot{0.5f, 0.5f};
    std::array<uint8_t, 24> render_data_key{};
    PPtr sprite_atlas;
    PPtr texture;
    PPtr alpha_texture;
};

struct SpriteAtlasData {
    PPtr texture;
    PPtr alpha_texture;
    Rect texture_rect;
    Vec2 texture_rect_offset;
    Vec2 atlas_rect_offset;
    Vec4 uv_transform;
    float downscale_multiplier = 1.0f;
    uint32_t settings_raw = 0;
};

struct SpriteAtlasAsset {
    std::string name;
    std::vector<PPtr> packed_sprites;
    std::vector<std::string> packed_sprite_names;
    std::vector<std::pair<std::array<uint8_t, 24>, SpriteAtlasData>> render_data_map;
    std::string tag;
    bool is_variant = false;
};

struct SpriteRendererAsset {
    PPtr game_object;
    bool enabled = true;
    int32_t sorting_layer_id = 0;
    int16_t sorting_order = 0;
    PPtr sprite;
    Color color{1.0f, 1.0f, 1.0f, 1.0f};
    bool flip_x = false;
    bool flip_y = false;
    int32_t draw_mode = 0; // UnityEngine.SpriteDrawMode: 0=Simple, 1=Sliced, 2=Tiled
    Vec2 size{0.0f, 0.0f};
    std::vector<PPtr> materials;
    int32_t mask_interaction = 0; // UnityEngine.SpriteMaskInteraction: 0=None, 1=Inside, 2=Outside
};

struct MeshRendererAsset {
    PPtr game_object;
    bool enabled = true;
    std::vector<PPtr> materials;
    int32_t sorting_layer_id = 0;
    int16_t sorting_order = 0;
};

struct MeshChannelDesc {
    uint8_t stream = 0;
    uint8_t offset = 0;
    uint8_t format = 0;
    uint8_t dimension = 0;
};

struct MeshSubMeshDesc {
    uint32_t first_byte = 0;
    uint32_t index_count = 0;
    int32_t topology = 0;
    uint32_t base_vertex = 0;
    uint32_t first_vertex = 0;
    uint32_t vertex_count = 0;
};

struct MeshAsset {
    std::string name;
    uint32_t vertex_count = 0;
    int32_t index_format = 0; // 0=UInt16, 1=UInt32
    std::vector<MeshSubMeshDesc> sub_meshes;
    std::vector<MeshChannelDesc> channels;
    std::vector<uint8_t> index_buffer;
    std::vector<uint8_t> inline_vertex_data;
    StreamingInfo stream_data;
};

struct SpriteMaskAsset {
    PPtr game_object;
    bool enabled = true;
    PPtr sprite;
    float alpha_cutoff = 0.2f;
    int32_t front_sorting_layer_id = 0;
    int32_t back_sorting_layer_id = 0;
    int16_t front_sorting_order = 0;
    int16_t back_sorting_order = 0;
    bool is_custom_range_active = false;
};

struct MaterialTexEnv {
    std::string name;
    PPtr texture;
    Vec2 scale{1.0f, 1.0f};
    Vec2 offset{0.0f, 0.0f};
};

struct MaterialAsset {
    std::string name;
    PPtr shader;
    int32_t custom_render_queue = -1;
    std::vector<MaterialTexEnv> tex_envs;
    std::vector<std::pair<std::string, int32_t>> ints;
    std::vector<std::pair<std::string, float>> floats;
    std::vector<std::pair<std::string, Color>> colors;
};

struct FontAsset {
    std::string name;
    float line_spacing = 0.0f;
    float font_size = 0.0f;
    std::vector<uint8_t> font_data;
    std::vector<std::string> font_names;
};

struct BuildSettingsAsset {
    std::vector<std::string> scenes;
};

struct ResourceManagerAsset {
    std::vector<std::pair<std::string, PPtr>> entries;
};

struct TagManagerAsset {
    std::vector<std::string> tags;
    std::vector<std::string> layers;
};

[[nodiscard]] Result<GameObjectAsset> decode_game_object(std::span<const uint8_t> payload,
                                                         bool big_endian = false);
[[nodiscard]] Result<TransformAsset> decode_transform(std::span<const uint8_t> payload,
                                                      bool big_endian = false);
[[nodiscard]] Result<RectTransformAsset> decode_rect_transform(std::span<const uint8_t> payload,
                                                               bool big_endian = false);
[[nodiscard]] Result<CanvasAsset> decode_canvas(std::span<const uint8_t> payload,
                                                const UnityVersion& version,
                                                bool big_endian = false);
[[nodiscard]] Result<CanvasAsset> decode_canvas(std::span<const uint8_t> payload,
                                                bool big_endian = false);
[[nodiscard]] Result<CanvasGroupAsset> decode_canvas_group(std::span<const uint8_t> payload,
                                                           bool big_endian = false);
[[nodiscard]] Result<CameraAsset> decode_camera(std::span<const uint8_t> payload,
                                                const UnityVersion& version,
                                                bool big_endian = false);
[[nodiscard]] Result<CameraAsset> decode_camera(std::span<const uint8_t> payload,
                                                bool big_endian = false);
[[nodiscard]] Result<MonoBehaviourHeader> decode_mono_behaviour_header(
    std::span<const uint8_t> payload, bool big_endian = false);
[[nodiscard]] Result<SpriteAsset> decode_sprite(std::span<const uint8_t> payload,
                                                bool big_endian = false);
[[nodiscard]] Result<SpriteAtlasAsset> decode_sprite_atlas(std::span<const uint8_t> payload,
                                                           const UnityVersion& version,
                                                           bool big_endian = false);
[[nodiscard]] Result<SpriteRendererAsset> decode_sprite_renderer(
    std::span<const uint8_t> payload, const UnityVersion& version, bool big_endian = false);
[[nodiscard]] Result<MeshRendererAsset> decode_mesh_renderer(
    std::span<const uint8_t> payload, const UnityVersion& version, bool big_endian = false);
[[nodiscard]] Result<MeshAsset> decode_mesh(
    std::span<const uint8_t> payload, const UnityVersion& version, bool big_endian = false);
void unpack_mesh_asset_geometry(
    const MeshAsset& mesh, std::span<const uint8_t> vertex_bytes, const UnityVersion& version,
    std::vector<Vec3>& out_positions, std::vector<Vec2>& out_uvs, std::vector<Color>& out_colors,
    std::vector<uint32_t>& out_indices,
    std::vector<std::pair<uint32_t, uint32_t>>* out_submesh_ranges = nullptr);
[[nodiscard]] Result<SpriteMaskAsset> decode_sprite_mask(
    std::span<const uint8_t> payload, const UnityVersion& version, bool big_endian = false);
[[nodiscard]] Result<MaterialAsset> decode_material(std::span<const uint8_t> payload,
                                                    const UnityVersion& version,
                                                    bool big_endian = false);
[[nodiscard]] Result<FontAsset> decode_font(std::span<const uint8_t> payload,
                                            bool big_endian = false);
[[nodiscard]] Result<BuildSettingsAsset> decode_build_settings(std::span<const uint8_t> payload,
                                                               bool big_endian = false);
[[nodiscard]] Result<ResourceManagerAsset> decode_resource_manager(
    std::span<const uint8_t> payload, bool big_endian = false);
[[nodiscard]] Result<TagManagerAsset> decode_tag_manager(std::span<const uint8_t> payload,
                                                         bool big_endian = false);
[[nodiscard]] Result<MonoScriptAsset> decode_mono_script(std::span<const uint8_t> payload,
                                                         bool big_endian = false);
[[nodiscard]] Result<TextAssetData> decode_text_asset(std::span<const uint8_t> payload,
                                                      bool big_endian = false);
[[nodiscard]] Result<Texture2DMeta> decode_texture2d_meta(std::span<const uint8_t> payload,
                                                          const UnityVersion& version,
                                                          bool big_endian = false);
[[nodiscard]] Result<AudioClipMeta> decode_audio_clip_meta(std::span<const uint8_t> payload,
                                                           bool big_endian = false);
[[nodiscard]] Result<VideoClipAsset> decode_video_clip(std::span<const uint8_t> payload,
                                                       const UnityVersion& version,
                                                       bool big_endian = false);
[[nodiscard]] Result<VideoPlayerAsset> decode_video_player(std::span<const uint8_t> payload,
                                                           const UnityVersion& version,
                                                           bool big_endian = false);

[[nodiscard]] const char* texture_format_name(int32_t fmt) noexcept;
[[nodiscard]] const char* audio_compression_name(int32_t fmt) noexcept;

} // namespace proscenia
