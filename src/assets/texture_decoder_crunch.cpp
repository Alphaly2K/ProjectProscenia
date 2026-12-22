#include "texture_decoder_ext.hpp"

#include "crn_decomp.h"

#include <cstddef>
#include <limits>

namespace proscenia::detail {

bool transcode_crunch_mip0_ext(std::span<const uint8_t> src, uint32_t& out_width,
                               uint32_t& out_height, int32_t& out_dxt_format,
                               std::vector<uint8_t>& out_dxt) {
    if (src.empty() || src.size() > static_cast<size_t>(std::numeric_limits<crnd::uint32>::max())) {
        return false;
    }
    const auto sz = static_cast<crnd::uint32>(src.size());
    crnd::crn_texture_info info{};
    if (!crnd::crnd_get_texture_info(src.data(), sz, &info) || info.m_width == 0 ||
        info.m_height == 0) {
        return false;
    }
    crnd::crn_level_info li{};
    if (!crnd::crnd_get_level_info(src.data(), sz, 0u, &li) || li.m_blocks_x == 0 ||
        li.m_blocks_y == 0 || li.m_bytes_per_block == 0) {
        return false;
    }
    const crn_format fund = crnd::crnd_get_fundamental_dxt_format(info.m_format);
    if (fund == cCRNFmtDXT1) {
        out_dxt_format = 10;
    } else if (fund == cCRNFmtDXT5) {
        out_dxt_format = 12;
    } else {
        return false;
    }
    const uint64_t row_pitch = static_cast<uint64_t>(li.m_blocks_x) * li.m_bytes_per_block;
    const uint64_t total_bytes = row_pitch * li.m_blocks_y;
    if (total_bytes == 0 || total_bytes > 256u * 1024u * 1024u) {
        return false;
    }
    out_dxt.resize(static_cast<size_t>(total_bytes));
    crnd::crnd_unpack_context ctx = crnd::crnd_unpack_begin(src.data(), sz);
    if (!ctx) {
        out_dxt.clear();
        return false;
    }
    void* dst_ptr = out_dxt.data();
    const bool ok = crnd::crnd_unpack_level(ctx, &dst_ptr, static_cast<crnd::uint32>(total_bytes),
                                            static_cast<crnd::uint32>(row_pitch), 0u);
    crnd::crnd_unpack_end(ctx);
    if (!ok) {
        out_dxt.clear();
        return false;
    }
    out_width = info.m_width;
    out_height = info.m_height;
    return true;
}

} // namespace proscenia::detail
