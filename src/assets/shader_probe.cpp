#include "unitas/assets/shader_probe.hpp"

#include <cstring>

namespace unitas {

namespace {

uint32_t s_u32_le(std::span<const uint8_t> b, size_t off) noexcept {
    return static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8u) |
           (static_cast<uint32_t>(b[off + 2]) << 16u) | (static_cast<uint32_t>(b[off + 3]) << 24u);
}

bool tag_eq(std::span<const uint8_t> b, size_t off, const char tag[4]) noexcept {
    return b[off] == static_cast<uint8_t>(tag[0]) && b[off + 1] == static_cast<uint8_t>(tag[1]) &&
           b[off + 2] == static_cast<uint8_t>(tag[2]) && b[off + 3] == static_cast<uint8_t>(tag[3]);
}

DxbcStage decode_stage(uint16_t type) noexcept {
    switch (type) {
        case 0: return DxbcStage::Pixel;
        case 1: return DxbcStage::Vertex;
        case 2: return DxbcStage::Geometry;
        case 3: return DxbcStage::Hull;
        case 4: return DxbcStage::Domain;
        case 5: return DxbcStage::Compute;
        default: return DxbcStage::Unknown;
    }
}

} // namespace

const char* dxbc_stage_name(DxbcStage stage) noexcept {
    switch (stage) {
        case DxbcStage::Pixel: return "PS";
        case DxbcStage::Vertex: return "VS";
        case DxbcStage::Geometry: return "GS";
        case DxbcStage::Hull: return "HS";
        case DxbcStage::Domain: return "DS";
        case DxbcStage::Compute: return "CS";
        case DxbcStage::Unknown: return "??";
    }
    return "??";
}

ShaderDxbcScan scan_dxbc_containers(std::span<const uint8_t> bytes) {
    ShaderDxbcScan scan{};
    if (bytes.size() < 36u) {
        return scan;
    }

    // Public DXBC header layout:
    //  0..3  "DXBC"
    //  4..19 16-byte checksum/digest
    // 20..23 version (expected 1)
    // 24..27 totalSize
    // 28..31 chunkCount
    // 32..   chunkCount * u32 chunk offsets (relative to container start)
    for (size_t i = 0; i + 32u <= bytes.size(); ++i) {
        if (bytes[i] != 'D' || !tag_eq(bytes, i, "DXBC")) {
            continue;
        }
        const uint32_t ver = s_u32_le(bytes, i + 20u);
        const uint32_t total_sz = s_u32_le(bytes, i + 24u);
        const uint32_t chunk_cnt = s_u32_le(bytes, i + 28u);
        if (ver != 1u || total_sz < 32u || chunk_cnt == 0u || chunk_cnt > 64u) {
            continue;
        }
        if (total_sz > bytes.size() - i) {
            continue;
        }
        const size_t dir_end = 32u + static_cast<size_t>(chunk_cnt) * 4u;
        if (dir_end > total_sz) {
            continue;
        }

        const auto container = bytes.subspan(i, total_sz);
        DxbcBlobInfo info{};
        info.offset_in_payload = i;
        info.total_size = total_sz;
        info.chunk_count = chunk_cnt;
        bool valid = true;

        for (uint32_t c = 0; c < chunk_cnt; ++c) {
            const uint32_t ch_off = s_u32_le(container, 32u + static_cast<size_t>(c) * 4u);
            if (static_cast<size_t>(ch_off) + 8u > total_sz) {
                valid = false;
                break;
            }
            const uint32_t ch_sz = s_u32_le(container, static_cast<size_t>(ch_off) + 4u);
            if (static_cast<size_t>(ch_off) + 8u + ch_sz > total_sz) {
                valid = false;
                break;
            }
            if (tag_eq(container, ch_off, "RDEF")) info.has_rdef = true;
            else if (tag_eq(container, ch_off, "ISGN")) info.has_isgn = true;
            else if (tag_eq(container, ch_off, "OSGN")) info.has_osgn = true;
            else if (tag_eq(container, ch_off, "SHEX") || tag_eq(container, ch_off, "SHDR")) {
                if (container[ch_off + 2] == 'E') info.has_shex = true;
                else info.has_shdr = true;
                if (ch_sz >= 4u) {
                    const uint32_t ver_tok = s_u32_le(container, static_cast<size_t>(ch_off) + 8u);
                    info.minor_version = static_cast<uint8_t>(ver_tok & 0x0Fu);
                    info.major_version = static_cast<uint8_t>((ver_tok >> 4u) & 0x0Fu);
                    info.stage = decode_stage(static_cast<uint16_t>((ver_tok >> 16u) & 0xFFFFu));
                }
            }
        }

        if (valid) {
            scan.blobs.push_back(info);
            i += total_sz - 1u; // Advance past validated container.
        }
    }

    return scan;
}

} // namespace unitas
