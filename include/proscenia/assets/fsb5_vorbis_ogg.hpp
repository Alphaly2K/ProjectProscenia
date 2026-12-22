#pragma once

#include "proscenia/assets/fsb5.hpp"
#include "proscenia/core/result.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace proscenia {

// Reconstructs a standard Ogg Vorbis bitstream from a raw FSB5 Vorbis sample payload
// given the matching Vorbis setup header packet (looked up externally by sample.vorbis_crc32).
// Pure C++20, zero external dependencies.
[[nodiscard]] Result<std::vector<uint8_t>> rebuild_fsb5_vorbis_to_ogg(
    const Fsb5Sample& sample,
    std::span<const uint8_t> sample_payload,
    std::span<const uint8_t> setup_header_packet,
    uint8_t blocksize_short_log2 = 8u,
    uint8_t blocksize_long_log2 = 11u);

} // namespace proscenia
