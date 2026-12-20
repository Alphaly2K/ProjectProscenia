#pragma once

#include "unitas/assets/unity_version.hpp"
#include "unitas/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>

namespace unitas {

enum class BundleCompressionKind : uint8_t {
    None = 0,
    Lzma = 1,
    Lz4 = 2,
    Lz4Hc = 3,
    Lzham = 4,
    Unknown = 255,
};

// Lightweight header probe for UnityFS asset bundles and data.unity3d containers.
struct AssetBundleHeader {
    std::string signature;       // Expected "UnityFS"
    uint32_t format_version = 0; // Typically 6, 7, or 8
    std::string player_version;  // Often "5.x.x"
    UnityVersion engine_version;
    uint64_t total_size = 0;
    uint32_t compressed_blocks_info_size = 0;
    uint32_t uncompressed_blocks_info_size = 0;
    uint32_t flags = 0;
    BundleCompressionKind info_compression = BundleCompressionKind::None;
    bool blocks_info_at_end = false;

    [[nodiscard]] static Result<AssetBundleHeader> probe(std::span<const uint8_t> bytes);
    [[nodiscard]] static Result<AssetBundleHeader> probe_file(const std::string& path_utf8);
};

} // namespace unitas
