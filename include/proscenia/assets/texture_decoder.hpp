#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace proscenia {

struct DecodedImageRgba8 {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels; // Tightly packed RGBA8 (width * height * 4 bytes).
};

struct TranscodedCompressedMip0 {
    uint32_t width = 0;
    uint32_t height = 0;
    int32_t unity_format = 0;    // Normalized to 10 (DXT1/BC1), 12 (DXT5/BC3), or 25 (BC7).
    std::vector<uint8_t> blocks; // Tightly packed mip-0 blocks in Unity bottom-up row order.
};

// Pure C++ texture decoder supporting Alpha8 (1), RGB24 (3), RGBA32 (4),
// ARGB32 (5), DXT1/BC1 (10), DXT5/BC3 (12), RGBA4444 (13), BGRA32 (14),
// and optional BC7 (25) / Crunch (28, 29) using documented public block formats.
[[nodiscard]] Result<DecodedImageRgba8> decode_texture_to_rgba8(
    std::span<const uint8_t> src, uint32_t width, uint32_t height, int32_t unity_texture_format);

// Extracts or transcodes raw GPU-ready BC1 (10), BC3 (12), or BC7 (25) mip-0 blocks without
// software-decoding to RGBA8 (including Crunch 28/29 -> BC1/BC3). Preserves Unity bottom-up
// block row order. Returns Unsupported for non-BCn formats.
[[nodiscard]] Result<TranscodedCompressedMip0> extract_compressed_mip0_blocks(
    std::span<const uint8_t> src, uint32_t width, uint32_t height, int32_t unity_texture_format);

// Computes expected byte size of mip 0 for supported formats (returns 0 if unsupported).
[[nodiscard]] size_t expected_texture_mip0_bytes(uint32_t width, uint32_t height,
                                                 int32_t unity_texture_format) noexcept;

} // namespace proscenia
