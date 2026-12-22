#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace proscenia::detail {

#if defined(PROSCENIA_HAS_BCDEC)
void decode_bc7_block_ext(const uint8_t* compressed_block, uint8_t out_rgba[16][4]) noexcept;
#endif

#if defined(PROSCENIA_HAS_CRUNCH)
// Transcodes Crunch (Unity CRN v2, DXT1Crunched/DXT5Crunched) mip 0 into raw DXT1 (fmt=10)
// or DXT5 (fmt=12) blocks.
bool transcode_crunch_mip0_ext(std::span<const uint8_t> src, uint32_t& out_width,
                               uint32_t& out_height, int32_t& out_dxt_format,
                               std::vector<uint8_t>& out_dxt);
#endif

} // namespace proscenia::detail
