#pragma once

#include "unitas/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace unitas {

enum class DxbcStage : uint8_t {
    Unknown = 0,
    Pixel = 1,
    Vertex = 2,
    Geometry = 3,
    Hull = 4,
    Domain = 5,
    Compute = 6,
};

struct DxbcBlobInfo {
    size_t offset_in_payload = 0;
    uint32_t total_size = 0;
    uint32_t chunk_count = 0;
    DxbcStage stage = DxbcStage::Unknown;
    uint8_t major_version = 0;
    uint8_t minor_version = 0;
    bool has_rdef = false;
    bool has_isgn = false;
    bool has_osgn = false;
    bool has_shex = false;
    bool has_shdr = false;
};

struct ShaderDxbcScan {
    std::vector<DxbcBlobInfo> blobs;
};

// Scans a Shader object payload (or raw binary blob) for valid DXBC containers
// and inspects their public chunk directory and shader model/stage header.
[[nodiscard]] ShaderDxbcScan scan_dxbc_containers(std::span<const uint8_t> bytes);

[[nodiscard]] const char* dxbc_stage_name(DxbcStage stage) noexcept;

} // namespace unitas
