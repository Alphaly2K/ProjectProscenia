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

// Pure C++ texture decoder supporting Alpha8 (1), RGB24 (3), RGBA32 (4),
// ARGB32 (5), DXT1/BC1 (10), and DXT5/BC3 (12) using documented public block formats.
[[nodiscard]] Result<DecodedImageRgba8> decode_texture_to_rgba8(
    std::span<const uint8_t> src, uint32_t width, uint32_t height, int32_t unity_texture_format);

// Computes expected byte size of mip 0 for supported formats (returns 0 if unsupported).
[[nodiscard]] size_t expected_texture_mip0_bytes(uint32_t width, uint32_t height,
                                                 int32_t unity_texture_format) noexcept;

} // namespace proscenia
