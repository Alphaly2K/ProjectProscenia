#pragma once

#include "proscenia/assets/unity_version.hpp"
#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace proscenia {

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
    size_t header_end_offset = 0;

    [[nodiscard]] static Result<AssetBundleHeader> probe(std::span<const uint8_t> bytes);
    [[nodiscard]] static Result<AssetBundleHeader> probe_file(const std::string& path_utf8);
};

struct AssetBundleBlockInfo {
    uint32_t uncompressed_size = 0;
    uint32_t compressed_size = 0;
    uint16_t flags = 0;
    [[nodiscard]] BundleCompressionKind compression() const noexcept;
};

struct AssetBundleNodeInfo {
    uint64_t offset = 0;
    uint64_t size = 0;
    uint32_t flags = 0;
    std::string path;
};

struct AssetBundleDirectory {
    AssetBundleHeader header;
    uint64_t data_offset = 0;
    std::vector<AssetBundleBlockInfo> blocks;
    std::vector<AssetBundleNodeInfo> nodes;

    [[nodiscard]] static Result<AssetBundleDirectory> parse(std::span<const uint8_t> bytes);
    [[nodiscard]] static Result<AssetBundleDirectory> parse_file(const std::string& path_utf8);
    [[nodiscard]] Result<std::vector<uint8_t>> extract_node(
        std::span<const uint8_t> bundle_bytes, const std::string& node_path) const;
    [[nodiscard]] Result<std::vector<uint8_t>> extract_node_range(
        std::span<const uint8_t> bundle_bytes, const std::string& node_path, uint64_t offset,
        uint64_t size) const;
    [[nodiscard]] Result<std::vector<uint8_t>> extract_node_from_file(
        const std::string& path_utf8, const std::string& node_path) const;
    [[nodiscard]] Result<std::vector<uint8_t>> extract_node_range_from_file(
        const std::string& path_utf8, const std::string& node_path, uint64_t offset,
        uint64_t size) const;
};

} // namespace proscenia
