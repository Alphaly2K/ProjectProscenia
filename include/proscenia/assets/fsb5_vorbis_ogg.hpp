#pragma once

#include "proscenia/assets/fsb5.hpp"
#include "proscenia/core/result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace proscenia {

// Looks up a built-in FSB5 Vorbis setup header packet by sample.vorbis_crc32.
// Backed by a compact LZMA1-compressed table derived from MIT-licensed python-fsb5
// (see THIRD_PARTY_NOTICES.md). Decompressed lazily once (thread-safe).
// Returned span has static storage duration; returns std::nullopt if absent.
[[nodiscard]] std::optional<std::span<const uint8_t>>
lookup_builtin_fsb5_vorbis_setup_header(uint32_t crc32);

// Number of entries in the built-in FSB5 Vorbis setup header table.
[[nodiscard]] size_t builtin_fsb5_vorbis_setup_header_count() noexcept;

// Reconstructs a standard Ogg Vorbis bitstream from a raw FSB5 Vorbis sample payload
// given the matching Vorbis setup header packet (looked up externally or via
// lookup_builtin_fsb5_vorbis_setup_header(sample.vorbis_crc32)).
// Pure C++20, zero external dependencies.
[[nodiscard]] Result<std::vector<uint8_t>> rebuild_fsb5_vorbis_to_ogg(
    const Fsb5Sample& sample,
    std::span<const uint8_t> sample_payload,
    std::span<const uint8_t> setup_header_packet,
    uint8_t blocksize_short_log2 = 8u,
    uint8_t blocksize_long_log2 = 11u);

} // namespace proscenia
