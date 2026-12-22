#pragma once

#include "proscenia/assets/unity_version.hpp"
#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace proscenia {

// Structural representation of a Unity SerializedFile (.assets, level*, globalgamemanagers).
// Designed from documented public format conventions and verified against synthetic fixtures.
struct SerializedFileHeader {
    uint32_t metadata_size = 0;
    uint64_t file_size = 0;
    uint32_t format_version = 0;
    uint64_t data_offset = 0;
    bool big_endian = false;
};

struct SerializedTypeEntry {
    int32_t class_id = 0;
    bool is_stripped = false;
    int16_t script_type_index = -1;
    bool has_type_tree = false;
    uint32_t type_tree_node_count = 0;
};

struct SerializedObjectInfo {
    int64_t path_id = 0;
    uint64_t byte_start = 0; // Relative to data_offset in the file.
    uint32_t byte_size = 0;
    int32_t type_index = 0;
    int32_t class_id = 0;
};

struct SerializedExternalRef {
    std::string asset_name;
    std::string path_name;
    int32_t type = 0;
};

struct SerializedFile {
    SerializedFileHeader header;
    UnityVersion unity_version;
    int32_t target_platform = 0;
    bool type_tree_enabled = false;
    std::vector<SerializedTypeEntry> types;
    std::vector<SerializedObjectInfo> objects;
    std::vector<SerializedExternalRef> externals;

    // Supports modern SerializedFile layouts (format v17..v22+).
    [[nodiscard]] static Result<SerializedFile> parse(std::span<const uint8_t> bytes);
    [[nodiscard]] static Result<SerializedFile> parse_file(const std::string& path_utf8);
    [[nodiscard]] Result<std::span<const uint8_t>> object_payload(
        std::span<const uint8_t> file_bytes, const SerializedObjectInfo& obj) const noexcept;
};

} // namespace proscenia
