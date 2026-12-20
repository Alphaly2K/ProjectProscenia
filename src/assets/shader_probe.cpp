#include "unitas/assets/shader_probe.hpp"

#include "unitas/assets/lz4_block.hpp"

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

Result<ShaderBlobTable> find_shader_blob_table(std::span<const uint8_t> payload) {
    if (payload.size() < 48u) {
        return Result<ShaderBlobTable>::fail(ErrorCode::FormatError, "Shader payload too small");
    }

    // Search backwards for the SerializedShader compressed blob vectors:
    //   platforms[] (u32 count + count*u32)
    //   offsets[][] / compressedLengths[][] / decompressedLengths[][]
    //   compressedBlob[] (u32 len + len bytes)
    for (size_t o = payload.size() - 24u;; o -= 4u) {
        const size_t aligned = o & ~size_t{3u};
        const uint32_t n = s_u32_le(payload, aligned);
        if (n >= 1u && n <= 16u && aligned + 4u + static_cast<size_t>(n) * 4u <= payload.size()) {
            bool plats_ok = true;
            std::vector<uint32_t> plats(n);
            for (uint32_t i = 0; i < n; ++i) {
                const uint32_t p = s_u32_le(payload, aligned + 4u + static_cast<size_t>(i) * 4u);
                if (p >= 64u) {
                    plats_ok = false;
                    break;
                }
                plats[i] = p;
            }
            if (plats_ok) {
                size_t cur = aligned + 4u + static_cast<size_t>(n) * 4u;
                std::vector<std::vector<uint32_t>> tables[3];
                bool nested_ok = true;
                for (int t = 0; t < 3 && nested_ok; ++t) {
                    if (cur + 4u > payload.size()) {
                        nested_ok = false;
                        break;
                    }
                    const uint32_t m = s_u32_le(payload, cur);
                    cur += 4u;
                    if (m != n) {
                        nested_ok = false;
                        break;
                    }
                    tables[t].resize(m);
                    for (uint32_t i = 0; i < m; ++i) {
                        if (cur + 4u > payload.size()) {
                            nested_ok = false;
                            break;
                        }
                        const uint32_t c = s_u32_le(payload, cur);
                        cur += 4u;
                        if (c == 0u || c > 64u ||
                            static_cast<size_t>(c) * 4u > payload.size() - cur) {
                            nested_ok = false;
                            break;
                        }
                        tables[t][i].resize(c);
                        for (uint32_t k = 0; k < c; ++k) {
                            tables[t][i][k] = s_u32_le(payload, cur);
                            cur += 4u;
                        }
                    }
                }
                if (nested_ok && cur + 4u <= payload.size()) {
                    const uint32_t blob_len = s_u32_le(payload, cur);
                    const size_t blob_off = cur + 4u;
                    const size_t rem = payload.size() - blob_off;
                    if (blob_len > 0u && blob_len <= rem) {
                        bool ranges_ok = true;
                        ShaderBlobTable out{};
                        out.blob_data_offset = blob_off;
                        out.blob_data_size = blob_len;
                        for (uint32_t i = 0; i < n && ranges_ok; ++i) {
                            if (tables[0][i].size() != tables[1][i].size() ||
                                tables[0][i].size() != tables[2][i].size()) {
                                ranges_ok = false;
                                break;
                            }
                            for (size_t k = 0; k < tables[0][i].size(); ++k) {
                                const uint32_t off = tables[0][i][k];
                                const uint32_t cl = tables[1][i][k];
                                const uint32_t dl = tables[2][i][k];
                                if (off > blob_len || cl > blob_len - off || dl == 0u ||
                                    dl > 128u * 1024u * 1024u) {
                                    ranges_ok = false;
                                    break;
                                }
                                out.programs.push_back(
                                    ShaderCompressedProgram{plats[i], off, cl, dl});
                            }
                        }
                        if (ranges_ok && !out.programs.empty()) {
                            return Result<ShaderBlobTable>::ok(std::move(out));
                        }
                    }
                }
            }
        }
        if (o < 4u) break;
    }

    return Result<ShaderBlobTable>::fail(ErrorCode::NotFound,
                                         "Shader compressedBlob table not found");
}

Result<ShaderDxbcScan> extract_shader_dxbc(std::span<const uint8_t> payload,
                                           uint32_t target_platform) {
    auto tbl_r = find_shader_blob_table(payload);
    if (!tbl_r) {
        return Result<ShaderDxbcScan>::fail(tbl_r.error().code, tbl_r.error().message);
    }
    const auto& tbl = tbl_r.value();
    const auto blob = payload.subspan(tbl.blob_data_offset, tbl.blob_data_size);

    ShaderDxbcScan combined{};
    bool matched_platform = false;
    for (const auto& prog : tbl.programs) {
        if (prog.platform != target_platform) continue;
        matched_platform = true;
        const auto comp = blob.subspan(prog.offset, prog.compressed_length);
        auto dec_r = decompress_lz4_block(comp, prog.decompressed_length);
        if (!dec_r) {
            return Result<ShaderDxbcScan>::fail(dec_r.error().code, dec_r.error().message);
        }
        auto scan = scan_dxbc_containers(dec_r.value());
        for (auto& info : scan.blobs) {
            combined.blobs.push_back(info);
        }
    }
    if (!matched_platform) {
        return Result<ShaderDxbcScan>::fail(ErrorCode::NotFound,
                                            "No shader program for target platform");
    }
    return Result<ShaderDxbcScan>::ok(std::move(combined));
}

} // namespace unitas
