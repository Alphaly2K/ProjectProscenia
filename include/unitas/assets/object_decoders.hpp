#pragma once

#include "unitas/assets/unity_version.hpp"
#include "unitas/core/math.hpp"
#include "unitas/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace unitas {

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

[[nodiscard]] Result<GameObjectAsset> decode_game_object(std::span<const uint8_t> payload,
                                                         bool big_endian = false);
[[nodiscard]] Result<TransformAsset> decode_transform(std::span<const uint8_t> payload,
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

[[nodiscard]] const char* texture_format_name(int32_t fmt) noexcept;
[[nodiscard]] const char* audio_compression_name(int32_t fmt) noexcept;

} // namespace unitas
