#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace proscenia {

// Bounds-checked pure C++ LZ4 block decompressor (per public LZ4 block format specification).
// Used for UnityFS compressed block metadata and data blocks without external dependencies.
[[nodiscard]] Result<std::vector<uint8_t>> decompress_lz4_block(std::span<const uint8_t> src,
                                                                  size_t uncompressed_size);

} // namespace proscenia
