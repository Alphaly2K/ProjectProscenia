#pragma once

#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace proscenia {

// Bounds-checked pure C++20 LZMA1 decompressor (per public LZMA format specification:
// 5-byte properties [props, dict_size_le32] followed by raw range-coded LZMA stream).
// Used for UnityFS compressed block metadata and data blocks without external dependencies.
[[nodiscard]] Result<std::vector<uint8_t>> decompress_lzma_block(std::span<const uint8_t> src,
                                                                   size_t uncompressed_size);

} // namespace proscenia
