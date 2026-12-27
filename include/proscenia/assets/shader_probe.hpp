#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace proscenia {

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

struct ExtractedDxbcBlob {
    DxbcBlobInfo info{};
    std::vector<uint8_t> bytes;
};

struct ShaderCompressedProgram {
    uint32_t platform = 0; // Unity BuildTarget/ShaderCompilerPlatform (e.g. 4 = D3D11)
    uint32_t offset = 0;
    uint32_t compressed_length = 0;
    uint32_t decompressed_length = 0;
};

struct ShaderBlobTable {
    std::vector<ShaderCompressedProgram> programs;
    size_t blob_data_offset = 0;
    uint32_t blob_data_size = 0;
};

// Scans a Shader object payload (or raw binary blob) for valid DXBC containers
// and inspects their public chunk directory and shader model/stage header.
[[nodiscard]] ShaderDxbcScan scan_dxbc_containers(std::span<const uint8_t> bytes);

// Locates the trailing Unity SerializedShader compressed blob table (platforms, offsets,
// compressedLengths, decompressedLengths, compressedBlob) without requiring TypeTree.
[[nodiscard]] Result<ShaderBlobTable> find_shader_blob_table(std::span<const uint8_t> payload);

// Decompresses a D3D11 (platform=4) program slice from ShaderBlobTable via LZ4 block decoding
// and scans the resulting bytes for valid DXBC containers.
[[nodiscard]] Result<ShaderDxbcScan> extract_shader_dxbc(std::span<const uint8_t> payload,
                                                         uint32_t target_platform = 4u);

// Same as extract_shader_dxbc(), also returning raw validated DXBC container bytes for translation.
[[nodiscard]] Result<std::vector<ExtractedDxbcBlob>>
extract_shader_dxbc_blobs(std::span<const uint8_t> payload, uint32_t target_platform = 4u);

// Synthesizes a minimal DXBC RDEF chunk from SHDR/SHEX declarations when Unity strips RDEF
// in standalone player builds. Returns the original bytes unchanged if RDEF already exists
// or if the buffer is not a valid DXBC container.
[[nodiscard]] std::vector<uint8_t> synthesize_dxbc_rdef(std::span<const uint8_t> dxbc_bytes);

// High-level ShaderLab blend mode classification matching RenderBackend BlendMode order.
enum class ShaderBlendKind : uint8_t {
    Alpha = 0,
    Additive = 1,
    Multiply = 2,
    Screen = 3,
};

struct ShaderMetadata {
    std::string name;
    ShaderBlendKind blend = ShaderBlendKind::Alpha;
    bool has_explicit_blend = false;
};

// Inspects a Unity Shader (class_id 48) serialized payload for its public shader name and
// primary forward/2D pass SerializedShaderState rtBlend0 blend factors.
[[nodiscard]] ShaderMetadata probe_shader_metadata(std::span<const uint8_t> payload,
                                                   bool big_endian = false);

[[nodiscard]] const char* dxbc_stage_name(DxbcStage stage) noexcept;

} // namespace proscenia
